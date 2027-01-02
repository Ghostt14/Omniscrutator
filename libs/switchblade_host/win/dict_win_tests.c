// Hermetic parser/TSV tests for dict_win.c, plus an opt-in live WinHTTP check.
//
// Build (from the repo root, with LLVM on PATH):
//   clang -std=c23 -fms-runtime-lib=dll -DUNICODE -D_UNICODE \
//     libs/switchblade_host/win/dict_win_tests.c -o .build/dict_win_tests.exe -lwinhttp
// Run:
//   .build/dict_win_tests.exe           # fixtures + cache, zero network
//   .build/dict_win_tests.exe --live    # one public lookup to test WinHTTP/DNS
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "dict_win.c"

// The engine calls these two host seams. The fixture tests never reach them; the cache test
// writes under a temporary LOCALAPPDATA so it never touches real user state.
uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b) {
    (void)host; (void)kind; (void)mods; (void)a; (void)b;
    return 0;
}

static void dict_test_mkdirs(wchar_t *path) {
    size_t n = wcslen(path);
    while (n > 1u && (path[n - 1u] == L'\\' || path[n - 1u] == L'/')) path[--n] = 0;
    for (size_t i = 1u; i < n; i++) {
        if (path[i] != L'\\' && path[i] != L'/') continue;
        if (i == 2u && path[1] == L':') continue;
        wchar_t saved = path[i];
        path[i] = 0;
        (void)CreateDirectoryW(path, NULL);
        path[i] = saved;
    }
    (void)CreateDirectoryW(path, NULL);
}

uint64_t switchblade_mac_write_private_file(const uint8_t *path, uint64_t path_len,
                                            const uint8_t *data, uint64_t data_len) {
    if (!path || path_len == 0 || !data) return 0;
    wchar_t wpath[2048];
    int n = MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)path_len, wpath, 2047);
    if (n <= 0) return 0;
    wpath[n] = 0;
    wchar_t dir[2048];
    wmemcpy(dir, wpath, (size_t)n + 1u);
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (slash) {
        *slash = 0;
        dict_test_mkdirs(dir);
    }
    HANDLE h = CreateFileW(wpath, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD wrote = 0;
    BOOL ok = WriteFile(h, data, (DWORD)data_len, &wrote, NULL) && wrote == (DWORD)data_len;
    CloseHandle(h);
    return ok ? 1u : 0u;
}

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        g_failures++; \
    } \
} while (0)

static void test_words(void) {
    char word[96], slug[96];
    const char *q = "  Ephemeral ";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "Ephemeral") == 0);
    CHECK(strcmp(slug, "%45phemeral") == 0);

    q = "New   York";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "New York") == 0);
    CHECK(strcmp(slug, "%4eew_%59ork") == 0);

    // #1869: preserve caller case and keep slugs distinct on case-insensitive NTFS.
    q = "January";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "January") == 0 && strcmp(slug, "%4aanuary") == 0);
    q = "Paris";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "Paris") == 0 && strcmp(slug, "%50aris") == 0);
    q = "German";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "German") == 0 && strcmp(slug, "%47erman") == 0);
    q = "german";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "german") == 0 && strcmp(slug, "german") == 0);

    // #1932: accept abbreviations with periods and reject period-only inputs.
    q = "e.g.";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "e.g.") == 0 && strcmp(slug, "e%2eg%2e") == 0);
    q = "i.e.";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "i.e.") == 0 && strcmp(slug, "i%2ee%2e") == 0);
    q = "a.m.";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "a.m.") == 0 && strcmp(slug, "a%2em%2e") == 0);
    CHECK(!dict_clean_word((const uint8_t *)".", 1, word, sizeof(word), slug, sizeof(slug)));
    CHECK(!dict_clean_word((const uint8_t *)"..", 2, word, sizeof(word), slug, sizeof(slug)));
    CHECK(!dict_clean_word((const uint8_t *)"...", 3, word, sizeof(word), slug, sizeof(slug)));

    q = "don't";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "don't") == 0);
    CHECK(strcmp(slug, "don_t") == 0);

    q = "foo/bar";
    CHECK(!dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(!dict_clean_word((const uint8_t *)"", 0, word, sizeof(word), slug, sizeof(slug)));
    q = "two words";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug, sizeof(slug)));
    CHECK(strcmp(word, "two words") == 0 && strcmp(slug, "two_words") == 0);

    // #1401 / #1869: accented UTF-8 words are accepted with case preserved and percent-encoded in slugs/URLs.
    char slug_big[DICT_SLUG_CAP];
    char enc[256];
    q = "caf\xC3\xA9";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug_big, sizeof(slug_big)));
    CHECK(strcmp(word, "caf\xC3\xA9") == 0 && strcmp(slug_big, "caf%c3%a9") == 0);
    dict_urlencode(word, enc, sizeof(enc));
    CHECK(strcmp(enc, "caf%C3%A9") == 0);

    q = "na\xC3\xAFve";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug_big, sizeof(slug_big)));
    CHECK(strcmp(word, "na\xC3\xAFve") == 0 && strcmp(slug_big, "na%c3%afve") == 0);

    q = "\xC3\xBC" "ber";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug_big, sizeof(slug_big)));
    CHECK(strcmp(word, "\xC3\xBC" "ber") == 0 && strcmp(slug_big, "%c3%bcber") == 0);

    q = "CAF\xC3\x89";
    CHECK(dict_clean_word((const uint8_t *)q, strlen(q), word, sizeof(word), slug_big, sizeof(slug_big)));
    CHECK(strcmp(word, "CAF\xC3\x89") == 0 && strcmp(slug_big, "%43%41%46%c3%89") == 0);

    // Reject invalid UTF-8, overlong sequences, surrogates, and Latin-1 operators.
    CHECK(!dict_clean_word((const uint8_t *)"bad\xFF", 4, word, sizeof(word), slug_big, sizeof(slug_big)));
    CHECK(!dict_clean_word((const uint8_t *)"\xC0\xAF", 2, word, sizeof(word), slug_big, sizeof(slug_big)));
    CHECK(!dict_clean_word((const uint8_t *)"\xED\xA0\x80", 3, word, sizeof(word), slug_big, sizeof(slug_big)));
    CHECK(!dict_clean_word((const uint8_t *)"\xC3\x97", 2, word, sizeof(word), slug_big, sizeof(slug_big)));
}

static void test_json(void) {
    char out[128];
    CHECK(dict_json_str("{\"x\":\"caf\\u00e9 \\\"quoted\\\"\"}", "x", out, sizeof(out)));
    CHECK(strcmp(out, "caf\xC3\xA9 \"quoted\"") == 0);

    CHECK(dict_json_str("{\"phonetic\":\"/x/\"}", "phonetic", out, sizeof(out)));
    char clean[64];
    dict_clean_phonetic(out, clean, sizeof(clean));
    CHECK(strcmp(clean, "x") == 0);

    CHECK(!dict_json_str("{\"x\":1}", "x", out, sizeof(out)));
}

static void test_tsv(void) {
    const char *def =
        "{\"word\":\"ephemeral\",\"phonetic\":\"/ɪˈfem(ə)rəl/\","
        "\"origin\":\"from Greek\",\"meanings\":[{\"partOfSpeech\":\"adjective\","
        "\"definitions\":[{\"definition\":\"lasting for a very short time\","
        "\"example\":\"fashions are ephemeral\"},{\"definition\":\"short-lived\"}],"
        "\"synonyms\":[]}]}";
    const char *syn =
        "[{\"word\":\"transitory\",\"tags\":[\"syn\"]},"
        "{\"word\":\"fleeting\"},{\"word\":\"ephemeral\"}]";
    const char *wik =
        "{\"query\":{\"pages\":{\"1\":{\"extract\":"
        "\"=== Etymology ===\\nFrom Greek eph\\u0113meros.\\n\\n=== Pronunciation ===\\n...\"}}}}";
    char tsv[DICT_TSV_CAP];
    size_t len = 0;
    CHECK(dict_build_ok("ephemeral", def, syn, wik, tsv, sizeof(tsv), &len));
    CHECK(len > 0 && len < sizeof(tsv));
    CHECK(strstr(tsv, "DICT_V1\tOK\t" DICT_SOURCE "\n") != NULL);
    CHECK(strstr(tsv, "HEAD\tephemeral\t\tɪˈfem(ə)rəl\t\n") != NULL);
    CHECK(strstr(tsv, "POS\tadjective\t\n") != NULL);
    CHECK(strstr(tsv, "DEF\t1\t0\t\tlasting for a very short time\tfashions are ephemeral\t\n") != NULL);
    CHECK(strstr(tsv, "DEF\t2\t0\t\tshort-lived\t\t\n") != NULL);
    CHECK(strstr(tsv, "THES_POS\tsynonyms\nTHES_SENSE\t1\t\n") != NULL);
    CHECK(strstr(tsv, "SYN\t0\t1\t\ttransitory\n") != NULL);
    CHECK(strstr(tsv, "SYN\t0\t1\t\tfleeting\n") != NULL);
    CHECK(strstr(tsv, "ETYM\t\tFrom Greek ephēmeros.\n") != NULL);
    CHECK(strstr(tsv, "\nephemeral\n") == NULL); // the lookup word never becomes a synonym

    char miss[DICT_TSV_CAP];
    const char *sug = "[{\"word\":\"ephemeral\"},{\"word\":\"serendipity\"}]";
    size_t ml = dict_build_miss("ephemral", sug, miss, sizeof(miss));
    CHECK(ml > 0);
    CHECK(strstr(miss, "DICT_V1\tMISS\t" DICT_SOURCE "\n") != NULL);
    CHECK(strstr(miss, "SUGGEST\tephemeral\tserendipity\n") != NULL);

    // #1402: unreachable service emits ERR rather than MISS.
    char err[128];
    size_t el = dict_build_err(err, sizeof(err));
    CHECK(el > 0);
    CHECK(strcmp(err, "DICT_V1\tERR\t" DICT_SOURCE "\n") == 0);

    // #1374: consecutive blocks sharing a part of speech continue numbering; a new heading resets to 1.
    const char *pupil_def =
        "[{\"word\":\"pupil\",\"meanings\":[{\"partOfSpeech\":\"noun\","
        "\"definitions\":[{\"definition\":\"A learner.\"},{\"definition\":\"An orphan ward.\"}]}]},"
        "{\"word\":\"pupil\",\"meanings\":[{\"partOfSpeech\":\"adjective\",\"definitions\":[]},"
        "{\"partOfSpeech\":\"noun\","
        "\"definitions\":[{\"definition\":\"Opening in the iris.\"},{\"definition\":\"Dark spot center.\"}]},"
        "{\"partOfSpeech\":\"verb\",\"definitions\":[{\"definition\":\"To tutor.\"}]}]}]";
    char pupil_tsv[DICT_TSV_CAP];
    size_t pupil_len = 0;
    CHECK(dict_build_ok("pupil", pupil_def, "[]", NULL, pupil_tsv, sizeof(pupil_tsv), &pupil_len));
    CHECK(strstr(pupil_tsv,
                 "POS\tnoun\t\n"
                 "DEF\t1\t0\t\tA learner.\t\t\n"
                 "DEF\t2\t0\t\tAn orphan ward.\t\t\n"
                 "DEF\t3\t0\t\tOpening in the iris.\t\t\n"
                 "DEF\t4\t0\t\tDark spot center.\t\t\n"
                 "POS\tverb\t\n"
                 "DEF\t1\t0\t\tTo tutor.\t\t\n") != NULL);

    const char *etym = "=== Etymology 1 ===\nFrom Latin.\n\n=== Noun ===\n...";
    char body[128];
    CHECK(dict_find_etymology(etym, body, sizeof(body)));
    CHECK(strcmp(body, "From Latin.") == 0);
}

static void test_etymology_long_and_english(void) {
    // Truncating JSON decode preserves UTF-8 boundaries; strict dict_json_str still rejects overflow.
    char small[5];
    CHECK(!dict_json_str("{\"x\":\"caf\xC3\xA9\"}", "x", small, sizeof(small)));
    CHECK(dict_json_str_ex("{\"x\":\"caf\xC3\xA9\"}", "x", small, sizeof(small), true));
    CHECK(strcmp(small, "caf") == 0);
    CHECK(dict_json_str_ex("{\"x\":\"caf\\u00e9\"}", "x", small, sizeof(small), true));
    CHECK(strcmp(small, "caf") == 0);

    // Wiktionary pages over 8 KB (and even over DICT_HTTP_MAX_WIK) keep their English etymology.
    const char *def = "[{\"partOfSpeech\":\"noun\",\"definition\":\"A canine.\"}]";
    const char *prefix =
        "{\"query\":{\"pages\":{\"1\":{\"extract\":"
        "\"== English ==\\n=== Etymology 1 ===\\n\\n"
        "Inherited from Middle English dogge, from Old English docga.\\n"
        "=== Noun ===\\n";
    const char *suffix = "\"}}}}";
    size_t sizes[2] = { 16384u, DICT_HTTP_MAX_WIK + 4096u };
    for (size_t i = 0; i < 2u; i++) {
        size_t pad = sizes[i];
        size_t plen = strlen(prefix), slen = strlen(suffix);
        char *wik = (char *)malloc(plen + pad + slen + 1u);
        CHECK(wik != NULL);
        if (!wik) return;
        memcpy(wik, prefix, plen);
        memset(wik + plen, 'a', pad);
        memcpy(wik + plen + pad, suffix, slen + 1u);
        char tsv[DICT_TSV_CAP];
        size_t len = 0;
        CHECK(dict_build_ok("dog", def, NULL, wik, tsv, sizeof(tsv), &len));
        CHECK(strstr(tsv, "ETYM\t\tInherited from Middle English dogge, from Old English docga.\n") != NULL);
        free(wik);
    }

    // Skip Translingual and later non-English sections (e.g. "run", "cat", "zap").
    const char *run_ext =
        "== Translingual ==\n=== Etymology ===\nAbbreviation of English Kirundi.\n"
        "== English ==\n=== Etymology 1 ===\nFrom Middle English runnen.\n"
        "==== Verb ====\nTo move swiftly.\n"
        "== French ==\n=== Etymology ===\nBorrowed from English.\n";
    char body[256];
    CHECK(dict_find_etymology(run_ext, body, sizeof(body)));
    CHECK(strcmp(body, "From Middle English runnen.") == 0);

    // Non-English-only page yields no etymology.
    CHECK(!dict_find_etymology("== French ==\n=== Etymology ===\nFrom Latin.\n", body, sizeof(body)));

    // CRLF line endings in headings are handled cleanly.
    const char *crlf = "== English ==\r\n=== Etymology ===\r\nFrom Old English.\r\n=== Noun ===\r\n";
    CHECK(dict_find_etymology(crlf, body, sizeof(body)));
    CHECK(strcmp(body, "From Old English.") == 0);

    // Long etymology body truncates on a UTF-8 boundary.
    char tiny[5];
    CHECK(dict_find_etymology("== English ==\n=== Etymology ===\ncaf\xC3\xA9\n", tiny, sizeof(tiny)));
    CHECK(strcmp(tiny, "caf") == 0);

    // #799: "fox" and "mix" have a Translingual language-code etymology before English.
    const char *fox_ext =
        "== Translingual ==\n=== Etymology ===\nClipping of English Formosan.\n=== Symbol ===\nfox\n"
        "== English ==\n=== Alternative forms ===\nfoxe\n"
        "=== Etymology ===\nFrom Middle English fox, from Old English fox.\n"
        "=== Pronunciation ===\nIPA\n"
        "== Latin ==\n=== Etymology ===\nUnrelated.\n";
    CHECK(dict_find_etymology(fox_ext, body, sizeof(body)));
    CHECK(strcmp(body, "From Middle English fox, from Old English fox.") == 0);

    const char *mix_ext =
        "== Translingual ==\n=== Etymology ===\nClipping of English Mixtec.\n"
        "== English ==\n=== Pronunciation ===\nIPA\n"
        "=== Etymology 1 ===\nFrom Middle English mixen.\n==== Verb ====\nTo blend.\n"
        "=== Etymology 2 ===\nFrom the verb.\n";
    CHECK(dict_find_etymology(mix_ext, body, sizeof(body)));
    CHECK(strcmp(body, "From Middle English mixen.") == 0);

    // #799: "gems" and "kits" have no English etymology; do not bleed into Dutch.
    const char *gems_ext =
        "== English ==\n=== Noun ===\nplural of gem\n=== Verb ===\nthird-person singular\n"
        "== Dutch ==\n=== Etymology ===\nFrom German G\xC3\xA4mse.\n";
    CHECK(!dict_find_etymology(gems_ext, body, sizeof(body)));

    const char *gems_wik =
        "{\"query\":{\"pages\":{\"1\":{\"extract\":"
        "\"== English ==\\n=== Noun ===\\nplural of gem\\n"
        "== Dutch ==\\n=== Etymology ===\\nFrom German G\\u00e4mse.\\n\"}}}}";
    char gems_tsv[DICT_TSV_CAP];
    size_t gems_len = 0;
    CHECK(dict_build_ok("gems", def, "[]", gems_wik, gems_tsv, sizeof(gems_tsv), &gems_len));
    CHECK(strstr(gems_tsv, "\nETYM\t") == NULL);

    const char *kits_ext =
        "== English ==\n=== Pronunciation ===\nIPA\n=== Noun ===\nplural of kit\n"
        "== Danish ==\n=== Noun ===\nkits\n"
        "== Dutch ==\n=== Etymology 1 ===\nBorrowed from English ketch.\n";
    CHECK(!dict_find_etymology(kits_ext, body, sizeof(body)));

    // #799: unspaced headings (==English==, ===Etymology 1===) and Middle English boundaries.
    const char *unspaced =
        "==Translingual==\n===Etymology===\nCode.\n"
        "==English==\n===Etymology 1===\nFrom Old English.\n====Noun====\nx\n"
        "==French==\n===Etymology===\nFrom Latin.\n";
    CHECK(dict_find_etymology(unspaced, body, sizeof(body)));
    CHECK(strcmp(body, "From Old English.") == 0);

    const char *mid_eng =
        "==English==\n===Noun===\nx\n"
        "==Middle English==\n===Etymology===\nFrom Old English.\n";
    CHECK(!dict_find_etymology(mid_eng, body, sizeof(body)));
    CHECK(!dict_find_etymology("== Middle English ==\n=== Etymology ===\nFrom Old English.\n",
                               body, sizeof(body)));
}

static void test_should_cache(void) {
    // #787: only cache when all three services returned non-empty bodies and a DEF row exists.
    const char *ok_tsv =
        "DICT_V1\tOK\t" DICT_SOURCE "\nHEAD\tephemeral\t\t\t\n"
        "POS\tadjective\t\nDEF\t1\t0\t\tShort-lived.\t\t\n";
    const char *etym_only =
        "DICT_V1\tOK\t" DICT_SOURCE "\nHEAD\tephemeral\t\t\t\n"
        "ETYM\t\tFrom Greek.\n";
    const char *def = "[{\"word\":\"ephemeral\"}]";
    const char *syn = "[]";
    const char *wik = "{\"query\":{\"pages\":{\"-1\":{\"missing\":\"\"}}}}";
    size_t ok_len = strlen(ok_tsv);

    CHECK(dict_should_cache(true, ok_tsv, ok_len, def, syn, wik));
    CHECK(!dict_should_cache(false, ok_tsv, ok_len, def, syn, wik));
    CHECK(!dict_should_cache(true, ok_tsv, 0, def, syn, wik));
    CHECK(!dict_should_cache(true, ok_tsv, ok_len, NULL, syn, wik));
    CHECK(!dict_should_cache(true, ok_tsv, ok_len, def, NULL, wik));
    CHECK(!dict_should_cache(true, ok_tsv, ok_len, def, syn, NULL));
    CHECK(!dict_should_cache(true, ok_tsv, ok_len, "", syn, wik));
    CHECK(!dict_should_cache(true, ok_tsv, ok_len, def, "", wik));
    CHECK(!dict_should_cache(true, ok_tsv, ok_len, def, syn, ""));
    CHECK(!dict_should_cache(true, etym_only, strlen(etym_only), def, syn, wik));
}

static void dict_test_clear_mem(void) {
    AcquireSRWLockExclusive(&g_dict_mu);
    for (int i = 0; i < DICT_MEM_RING; i++) {
        free(g_dict_mem[i].tsv);
        g_dict_mem[i].tsv = NULL;
        g_dict_mem[i].len = 0;
        g_dict_mem[i].key[0] = 0;
    }
    g_dict_mem_next = 0;
    ReleaseSRWLockExclusive(&g_dict_mu);
}

static void test_cache(void) {
    // Isolate the cache test: a unique temp root for this process, and restore the real
    // LOCALAPPDATA when done so no later test or host lane sees the fake one.
    wchar_t saved[1024];
    DWORD saved_n = GetEnvironmentVariableW(L"LOCALAPPDATA", saved,
                                            (DWORD)(sizeof(saved) / sizeof(saved[0])));
    bool had_saved = saved_n > 0 && saved_n < sizeof(saved) / sizeof(saved[0]);

    wchar_t tmp[1024];
    DWORD tn = GetTempPathW((DWORD)(sizeof(tmp) / sizeof(tmp[0])), tmp);
    CHECK(tn > 0 && tn < sizeof(tmp) / sizeof(tmp[0]));
    if (tn == 0 || tn >= sizeof(tmp) / sizeof(tmp[0])) {
        CHECK(SetEnvironmentVariableW(L"LOCALAPPDATA", had_saved ? saved : NULL) != 0);
        return;
    }
    wchar_t root[1200];
    int rn = swprintf(root, sizeof(root) / sizeof(root[0]), L"%lsdict-test-%lu-%llu", tmp,
                      (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64());
    CHECK(rn > 0 && (size_t)rn < sizeof(root) / sizeof(root[0]));
    if (rn <= 0 || (size_t)rn >= sizeof(root) / sizeof(root[0])) {
        CHECK(SetEnvironmentVariableW(L"LOCALAPPDATA", had_saved ? saved : NULL) != 0);
        return;
    }
    (void)CreateDirectoryW(root, NULL);
    CHECK(SetEnvironmentVariableW(L"LOCALAPPDATA", root) != 0);

    const char *tsv = "DICT_V1\tOK\tTest\nHEAD\tcacheword\t\t\t\nPOS\tnoun\t\nDEF\t1\t0\t\tA cached word.\t\t\n";
    size_t tl = strlen(tsv);
    CHECK(dict_write_cache("cacheword", tsv, tl));

    // #787: stale partial cache entries without a DEF row are ignored on read.
    const char *partial = "DICT_V1\tOK\tTest\nHEAD\tpartial\t\t\t\nETYM\t\tFrom Latin.\n";
    CHECK(dict_write_cache("partial", partial, strlen(partial)));
    char pbuf[256];
    CHECK(dict_read_cache("partial", pbuf, sizeof(pbuf)) == 0);
    CHECK(switchblade_mac_dict_lookup((const uint8_t *)"partial", 7, (uint8_t *)pbuf, sizeof(pbuf)) == 0);
    char ppath[2048];
    if (dict_cache_path("partial", ppath, sizeof(ppath))) {
        wchar_t wppath[2048];
        if (MultiByteToWideChar(CP_UTF8, 0, ppath, -1, wppath, 2048) > 0) {
            (void)DeleteFileW(wppath);
        }
    }

    char buf[256];
    size_t n = dict_read_cache("cacheword", buf, sizeof(buf));
    CHECK(n == tl && memcmp(buf, tsv, tl) == 0);

    uint8_t out[256];
    uint64_t got = switchblade_mac_dict_lookup((const uint8_t *)"cacheword", 9, out, sizeof(out));
    CHECK(got == tl && memcmp(out, tsv, tl) == 0 && out[tl] == 0);

    dict_test_clear_mem();
    got = switchblade_mac_dict_lookup((const uint8_t *)"cacheword", 9, out, sizeof(out));
    CHECK(got == tl && memcmp(out, tsv, tl) == 0);

    char path[2048];
    CHECK(dict_cache_path("cacheword", path, sizeof(path)));
    wchar_t wpath[2048];
    int wn = MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 2048);
    CHECK(wn > 0);
    if (wn > 0) {
        HANDLE h = CreateFileW(wpath, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        CHECK(h != INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE) {
            FILETIME now;
            GetSystemTimeAsFileTime(&now);
            ULARGE_INTEGER u;
            u.LowPart = now.dwLowDateTime;
            u.HighPart = now.dwHighDateTime;
            u.QuadPart -= 31ull * 86400ull * 10000000ull;
            FILETIME old;
            old.dwLowDateTime = u.LowPart;
            old.dwHighDateTime = u.HighPart;
            CHECK(SetFileTime(h, NULL, NULL, &old) != 0);
            CloseHandle(h);
        }
        dict_test_clear_mem();
        got = switchblade_mac_dict_lookup((const uint8_t *)"cacheword", 9, out, sizeof(out));
        CHECK(got == 0);
        (void)DeleteFileW(wpath);
    }

    // #1869 / #1932: case-distinct entries and dotted abbreviations do not collide on disk.
    {
        const char *g_up = "DICT_V1\tOK\tTest\nHEAD\tGerman\t\t\t\nDEF\t1\t0\t\tOf Germany.\t\t\n";
        const char *g_lo = "DICT_V1\tOK\tTest\nHEAD\tgerman\t\t\t\nDEF\t1\t0\t\tClosely related.\t\t\n";
        const char *eg = "DICT_V1\tOK\tTest\nHEAD\te.g.\t\t\t\nDEF\t1\t0\t\tFor example.\t\t\n";
        char gw1[96], gs1[DICT_SLUG_CAP], gw2[96], gs2[DICT_SLUG_CAP], ew[96], es[DICT_SLUG_CAP];
        CHECK(dict_clean_word((const uint8_t *)"German", 6, gw1, sizeof(gw1), gs1, sizeof(gs1)));
        CHECK(dict_clean_word((const uint8_t *)"german", 6, gw2, sizeof(gw2), gs2, sizeof(gs2)));
        CHECK(dict_clean_word((const uint8_t *)"e.g.", 4, ew, sizeof(ew), es, sizeof(es)));
        CHECK(dict_write_cache(gs1, g_up, strlen(g_up)));
        CHECK(dict_write_cache(gs2, g_lo, strlen(g_lo)));
        CHECK(dict_write_cache(es, eg, strlen(eg)));
        dict_test_clear_mem();
        uint64_t r1 = switchblade_mac_dict_lookup((const uint8_t *)"German", 6, out, sizeof(out));
        CHECK(r1 == strlen(g_up) && memcmp(out, g_up, r1) == 0);
        uint64_t r2 = switchblade_mac_dict_lookup((const uint8_t *)"german", 6, out, sizeof(out));
        CHECK(r2 == strlen(g_lo) && memcmp(out, g_lo, r2) == 0);
        uint64_t r3 = switchblade_mac_dict_lookup((const uint8_t *)"e.g.", 4, out, sizeof(out));
        CHECK(r3 == strlen(eg) && memcmp(out, eg, r3) == 0);
        const char *slugs[3] = { gs1, gs2, es };
        for (size_t i = 0u; i < 3u; i++) {
            char dp[2048];
            wchar_t wdp[2048];
            if (dict_cache_path(slugs[i], dp, sizeof(dp)) &&
                MultiByteToWideChar(CP_UTF8, 0, dp, -1, wdp, 2048) > 0) {
                (void)DeleteFileW(wdp);
            }
        }
    }

    dict_test_clear_mem();
    wchar_t child[2048];
    int cw = swprintf(child, sizeof(child) / sizeof(child[0]), L"%ls\\Switchblade\\dict", root);
    if (cw > 0) (void)RemoveDirectoryW(child);
    int sw = swprintf(child, sizeof(child) / sizeof(child[0]), L"%ls\\Switchblade", root);
    if (sw > 0) (void)RemoveDirectoryW(child);
    (void)RemoveDirectoryW(root);
    CHECK(SetEnvironmentVariableW(L"LOCALAPPDATA", had_saved ? saved : NULL) != 0);
    wchar_t after[1024];
    DWORD an = GetEnvironmentVariableW(L"LOCALAPPDATA", after,
                                       (DWORD)(sizeof(after) / sizeof(after[0])));
    if (had_saved) {
        CHECK(an == saved_n && wcscmp(after, saved) == 0);
    } else {
        CHECK(an == 0);
    }
}

static void test_live(void) {
    size_t len = 0;
    char *json = dict_http_get("https://api.dictionaryapi.dev/api/v2/entries/en/ephemeral",
                               DICT_HTTP_MAX_DEF, &len, NULL);
    if (!json || len == 0) {
        fprintf(stderr, "FAIL live: no HTTPS body (offline, proxy or TLS failure)\n");
        g_failures++;
        free(json);
        return;
    }
    CHECK(strstr(json, "\"definition\"") != NULL);
    free(json);
}

int main(int argc, char **argv) {
    test_words();
    test_json();
    test_tsv();
    test_etymology_long_and_english();
    test_should_cache();
    test_cache();
    if (argc > 1 && strcmp(argv[1], "--live") == 0) test_live();
    if (g_failures) {
        fprintf(stderr, "dict_win_tests: %d FAILED\n", g_failures);
        return 1;
    }
    printf("dict_win_tests: all checks passed%s\n", argc > 1 ? " (live)" : "");
    return 0;
}
