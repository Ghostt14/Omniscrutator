// Regression tests for .desktop env wrapper -C/--chdir and PATH= resolution (#2154).
// Included by desktop_launch_linux_test.c.
#pragma once

static void assert_env_exec_decision(const char *entry, const char *exec_val, bool expect_ok) {
    write_exec_desktop(entry, exec_val);
    reset_spawn();
    uint64_t got = switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry));
    if (expect_ok) {
        assert(got == 1u && g_spawn_calls == 1 && g_spawn_null_term);
    } else {
        assert(got == 0u && g_spawn_calls == 0);
    }
}

static void test_desktop_env_wrapper_cwd_and_path(void) {
    char base[] = "/tmp/sb-env-ctx-XXXXXX";
    assert(mkdtemp(base) != NULL);

    char bin[512], sub[512], tool[640], nested[640], plain[640], dir_entry[640], entry[512];
    snprintf(bin, sizeof(bin), "%s/bin", base);
    snprintf(sub, sizeof(sub), "%s/sb_nested_sub", bin);
    snprintf(tool, sizeof(tool), "%s/sb-env-tool", bin);
    snprintf(nested, sizeof(nested), "%s/sb-nested-tool", sub);
    snprintf(plain, sizeof(plain), "%s/not-exec", bin);
    snprintf(dir_entry, sizeof(dir_entry), "%s/a-dir", bin);
    snprintf(entry, sizeof(entry), "%s/org.example.EnvCtx.desktop", base);

    assert(mkdir(bin, 0700) == 0);
    assert(mkdir(sub, 0700) == 0);
    assert(mkdir(dir_entry, 0700) == 0);
    assert(symlink("/bin/pwd", tool) == 0);
    assert(symlink("/bin/pwd", nested) == 0);
    write_file(plain, "#!/bin/sh\n");
    assert(chmod(plain, 0600) == 0);

    char cmd[1536];

    // Directory supplied by -C / --chdir resolves relative targets and preserves argv.
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s ./sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    assert(g_spawn_argc == 4u && strcmp(g_spawn_argv[1], "-C") == 0 &&
           strcmp(g_spawn_argv[2], bin) == 0 && strcmp(g_spawn_argv[3], "./sb-env-tool") == 0);

    snprintf(cmd, sizeof(cmd), "/usr/bin/env --chdir=%s ./sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env --chdir %s ./sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C%s ./sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s bin/sb-env-tool", base);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s %s", bin, tool);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s -C %s ./sb-env-tool", base, bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s /usr/bin/env -C sb_nested_sub ./sb-nested-tool", bin);
    assert_env_exec_decision(entry, cmd, true);

    // Relative -C combines with the .desktop entry's Path= working directory.
    char body[1024];
    snprintf(body, sizeof(body),
             "[Desktop Entry]\nType=Application\nName=EnvCtx\nPath=%s\n"
             "Exec=/usr/bin/env -C bin ./sb-env-tool\n", base);
    write_file(entry, body);
    reset_spawn();
    assert(switchblade_mac_open_app_url((const uint8_t *)entry, strlen(entry)) == 1u);
    assert(g_spawn_calls == 1 && strcmp(g_spawn_wd, base) == 0);

    // PATH= supplied by env (including after --, -i, -, and -u PATH) resolves bare commands.
    snprintf(cmd, sizeof(cmd), "/usr/bin/env PATH=%s sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    assert(g_spawn_argc == 3u && strcmp(g_spawn_argv[2], "sb-env-tool") == 0);

    snprintf(cmd, sizeof(cmd), "/usr/bin/env PATH=/nonexistent:%s sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env PATH=%s %s", bin, tool);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -- PATH=%s sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -i PATH=%s sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env - PATH=%s sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -u PATH PATH=%s sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env PATH=/nonexistent PATH=%s sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, true);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s PATH=bin sb-env-tool", base);
    assert_env_exec_decision(entry, cmd, true);

    // Unsetting PATH falls back to the system default search path (_CS_PATH), matching execvp.
    assert_env_exec_decision(entry, "/usr/bin/env -i true", true);
    assert_env_exec_decision(entry, "/usr/bin/env -u PATH true", true);

    // Missing, non-executable, directory, invalid -C, and cleared/overridden PATH cases fail closed.
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s ./missing", bin);
    assert_env_exec_decision(entry, cmd, false);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s ./not-exec", bin);
    assert_env_exec_decision(entry, cmd, false);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s ./a-dir", bin);
    assert_env_exec_decision(entry, cmd, false);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s/no-such-dir /bin/true", base);
    assert_env_exec_decision(entry, cmd, false);
    assert_env_exec_decision(entry, "/usr/bin/env --chdir= /bin/true", false);
    // In a single env call, the last -C replaces the earlier one instead of chaining.
    snprintf(cmd, sizeof(cmd), "/usr/bin/env -C %s -C sb_nested_sub ./sb-nested-tool", bin);
    assert_env_exec_decision(entry, cmd, false);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env PATH=%s missing", bin);
    assert_env_exec_decision(entry, cmd, false);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env PATH=%s not-exec", bin);
    assert_env_exec_decision(entry, cmd, false);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env PATH=%s a-dir", bin);
    assert_env_exec_decision(entry, cmd, false);
    snprintf(cmd, sizeof(cmd), "/usr/bin/env PATH=%s PATH=/nonexistent sb-env-tool", bin);
    assert_env_exec_decision(entry, cmd, false);
    assert_env_exec_decision(entry, "/usr/bin/env PATH=/nonexistent env /bin/true", false);
    assert_env_exec_decision(entry, "/usr/bin/env PATH= true", false);
    assert_env_exec_decision(entry, "/usr/bin/env -i sb-env-tool", false);
    assert_env_exec_decision(entry, "/usr/bin/env -u PATH sb-env-tool", false);
    assert_env_exec_decision(entry, "/usr/bin/env --unset=PATH sb-env-tool", false);
    assert_env_exec_decision(entry, "/usr/bin/env -uPATH sb-env-tool", false);

    rm_rf(base);
}
