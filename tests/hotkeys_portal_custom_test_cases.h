// Included by tests/hotkeys_portal_linux_test.c (keeps hotkeys_portal_linux_test.c under 800 lines).
// Regression tests for #1187 part A: custom hotkey trigger_description tracking via GlobalShortcuts.

static void assert_id_trigger_eq(SbHotkeyMgr *mgr, uint32_t id, const char *want) {
    uint8_t buf[256] = { 0 };
    uint64_t n = sb_hk_portal_read_trigger(mgr, id, buf, sizeof(buf) - 1u);
    buf[n] = '\0';
    assert(n == strlen(want) && strcmp((const char *)buf, want) == 0);
}

static bool wait_status_for(ClientLog *cl, size_t from, uint32_t id, bool want_bound, int ms) {
    struct timespec dl = deadline_ms(ms);
    pthread_mutex_lock(&cl->mu);
    for (;;) {
        for (size_t i = from; i < cl->n_evs; i++) {
            if (cl->evs[i].id == id && cl->evs[i].bound == want_bound) {
                pthread_mutex_unlock(&cl->mu);
                return true;
            }
        }
        if (pthread_cond_timedwait(&cl->cv, &cl->mu, &dl) == ETIMEDOUT) {
            pthread_mutex_unlock(&cl->mu);
            return false;
        }
    }
}

static void test_custom_hotkey_assigned_triggers(void) {
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *sender = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
    assert(sender && !dbus_error_is_set(&err));
    dbus_connection_set_exit_on_disconnect(sender, FALSE);

    ClientLog cl = { 0 };
    pthread_mutex_init(&cl.mu, NULL);
    pthread_cond_init(&cl.cv, NULL);
    PortalMock pm;
    start_mock(&pm, 120, false, 0u, 0u, false);
    pthread_mutex_lock(&pm.mu);
    snprintf(pm.bind_trigger, sizeof(pm.bind_trigger), "Alt+Space");
    pm.bind_include_custom = true;
    snprintf(pm.custom_trigger, sizeof(pm.custom_trigger), "Alt+Space");
    pthread_mutex_unlock(&pm.mu);

    SbHotkeyMgr mgr = { 0 };
    // 1. KWin-style reassignment: sb-100 requested Alt+Shift+F, portal assigned Alt+Space.
    assert(sb_hk_portal_register_ex(&mgr, NULL, NULL, NULL, on_status, &cl, 1u, 49u, UI_MOD_OPT));
    assert(sb_hk_portal_register_ex(&mgr, NULL, NULL, NULL, on_status, &cl, 100u, 3u, UI_MOD_OPT | UI_MOD_SHIFT));
    assert(wait_status_for(&cl, 0u, 1u, true, 2000));
    assert(wait_status_for(&cl, 0u, 100u, true, 2000));
    assert_id_trigger_eq(&mgr, 1u, "Alt+Space");
    assert_id_trigger_eq(&mgr, 100u, "Alt+Space");
    assert_id_trigger_eq(&mgr, 101u, "");

    char ses[256];
    pthread_mutex_lock(&pm.mu);
    snprintf(ses, sizeof(ses), "%s", pm.last_session);
    pthread_mutex_unlock(&pm.mu);

    // 2. ShortcutsChanged reassigns sb-100 (trimmed); duplicate does not re-emit.
    size_t base = cl.n_evs;
    emit_shortcuts_changed(sender, ses, "sb-100", "  Meta+F \n", true);
    assert(wait_status_for(&cl, base, 100u, true, 2000));
    assert_id_trigger_eq(&mgr, 100u, "Meta+F");
    base = cl.n_evs;
    emit_shortcuts_changed(sender, ses, "sb-100", "Meta+F", true);
    sleep_ms(50);
    assert(cl.n_evs == base);

    // 3. ShortcutsChanged clears sb-100 -> emits (100, false) and removes stored trigger.
    emit_shortcuts_changed(sender, ses, "sb-100", "", true);
    assert(wait_status_for(&cl, base, 100u, false, 2000));
    assert_id_trigger_eq(&mgr, 100u, "");

    // 4. Custom-only session (no sb-1) still tracks BindShortcuts and ShortcutsChanged.
    pthread_mutex_lock(&pm.mu);
    snprintf(pm.custom_trigger, sizeof(pm.custom_trigger), "Ctrl+Alt+F");
    pthread_mutex_unlock(&pm.mu);
    base = cl.n_evs;
    assert(sb_hk_portal_unregister(&mgr, 1u));
    assert(wait_status_for(&cl, base, 100u, true, 2000));
    assert_id_trigger_eq(&mgr, 100u, "Ctrl+Alt+F");
    assert_id_trigger_eq(&mgr, 1u, "");

    pthread_mutex_lock(&pm.mu);
    snprintf(ses, sizeof(ses), "%s", pm.last_session);
    pthread_mutex_unlock(&pm.mu);
    base = cl.n_evs;
    emit_shortcuts_changed(sender, ses, "sb-100", "Meta+Shift+F", true);
    assert(wait_status_for(&cl, base, 100u, true, 2000));
    assert_id_trigger_eq(&mgr, 100u, "Meta+Shift+F");

    // 5. Session.Closed clears stored custom trigger and notifies (100, false).
    base = cl.n_evs;
    emit_session_closed(sender, ses);
    assert(wait_status_for(&cl, base, 100u, false, 2000));
    assert_id_trigger_eq(&mgr, 100u, "");

    // 6. Unregistering sb-100 clears its stored trigger immediately.
    base = cl.n_evs;
    assert(sb_hk_portal_register_ex(&mgr, NULL, NULL, NULL, on_status, &cl, 100u, 3u, UI_MOD_OPT | UI_MOD_SHIFT));
    assert(wait_status_for(&cl, base, 100u, true, 2000));
    assert_id_trigger_eq(&mgr, 100u, "Ctrl+Alt+F");
    assert(sb_hk_portal_unregister(&mgr, 100u));
    assert_id_trigger_eq(&mgr, 100u, "");

    sb_hk_portal_destroy(mgr.portal);
    stop_mock(&pm);
    dbus_connection_close(sender);
    dbus_connection_unref(sender);
    pthread_cond_destroy(&cl.cv);
    pthread_mutex_destroy(&cl.mu);
}

// Regression tests for #1860: slow portal probe timeout retries with backoff,
// unsupported backend stops retrying and reports unbound, and a portal that
// appears later via NameOwnerChanged is picked up without restarting.
static void test_portal_slow_start_and_late_owner(void) {
    // 1. First Properties.Get exceeds 250 ms probe timeout -> queued, retried, and bound.
    {
        PortalMock pm;
        start_mock(&pm, 40, false, 0u, 0u, false);
        pthread_mutex_lock(&pm.mu);
        pm.probe_delay_ms = 400;
        snprintf(pm.bind_trigger, sizeof(pm.bind_trigger), "Alt+Space");
        pthread_mutex_unlock(&pm.mu);

        ClientLog cl = { 0 };
        pthread_mutex_init(&cl.mu, NULL);
        pthread_cond_init(&cl.cv, NULL);
        SbHotkeyMgr mgr = { 0 };
        assert(sb_hk_portal_register_ex(&mgr, NULL, on_fire, &cl, on_status, &cl, 1u, 49u, UI_MOD_OPT));
        assert(wait_status(&cl, 1u, 3000) && cl.evs[0].id == 1u && cl.evs[0].bound);
        pthread_mutex_lock(&pm.mu);
        assert(pm.probe_calls >= 2);
        snprintf(pm.bind_trigger, sizeof(pm.bind_trigger), "Ctrl+Space");
        pthread_mutex_unlock(&pm.mu);
        assert(sb_hk_portal_register_ex(&mgr, NULL, on_fire, &cl, on_status, &cl, 1u, 49u, UI_MOD_CMD));
        assert(wait_status(&cl, 2u, 3000) && cl.evs[1].id == 1u && cl.evs[1].bound);

        sb_hk_portal_destroy(mgr.portal);
        stop_mock(&pm);
        pthread_cond_destroy(&cl.cv);
        pthread_mutex_destroy(&cl.mu);
    }

    // 2. Timeout followed by UnknownInterface stops retrying and emits (1, false).
    {
        PortalMock pm;
        start_mock(&pm, 41, false, 0u, 0u, false);
        pthread_mutex_lock(&pm.mu);
        pm.probe_delay_ms = 400;
        pm.probe_reject_iface = true;
        pthread_mutex_unlock(&pm.mu);

        ClientLog cl = { 0 };
        pthread_mutex_init(&cl.mu, NULL);
        pthread_cond_init(&cl.cv, NULL);
        SbHotkeyMgr mgr = { 0 };
        assert(sb_hk_portal_register_ex(&mgr, NULL, NULL, NULL, on_status, &cl, 1u, 49u, UI_MOD_OPT));
        assert(wait_status(&cl, 1u, 3000) && cl.evs[0].id == 1u && !cl.evs[0].bound);
        pthread_mutex_lock(&mgr.portal->mu);
        assert(!mgr.portal->available && !mgr.portal->retrying);
        pthread_mutex_unlock(&mgr.portal->mu);

        sb_hk_portal_destroy(mgr.portal);
        stop_mock(&pm);
        pthread_cond_destroy(&cl.cv);
        pthread_mutex_destroy(&cl.mu);
    }

    // 3. No portal at launch (ServiceUnknown) -> returns false, then recovers on NameOwnerChanged.
    {
        ClientLog cl = { 0 };
        pthread_mutex_init(&cl.mu, NULL);
        pthread_cond_init(&cl.cv, NULL);
        SbHotkeyMgr mgr = { 0 };
        assert(!sb_hk_portal_register_ex(&mgr, NULL, NULL, NULL, on_status, &cl, 1u, 49u, UI_MOD_OPT));

        PortalMock pm;
        start_mock(&pm, 42, false, 0u, 0u, false);
        struct timespec dl = deadline_ms(2000);
        bool ready = false;
        for (;;) {
            pthread_mutex_lock(&mgr.portal->mu);
            ready = mgr.portal->available;
            pthread_mutex_unlock(&mgr.portal->mu);
            if (ready) break;
            struct timespec now;
            clock_gettime(CLOCK_REALTIME, &now);
            if (now.tv_sec > dl.tv_sec || (now.tv_sec == dl.tv_sec && now.tv_nsec >= dl.tv_nsec)) break;
            sleep_ms(20);
        }
        assert(ready);
        assert(sb_hk_portal_register_ex(&mgr, NULL, NULL, NULL, on_status, &cl, 1u, 49u, UI_MOD_CMD));
        assert(wait_status(&cl, 1u, 2000) && cl.evs[0].id == 1u && cl.evs[0].bound);

        sb_hk_portal_destroy(mgr.portal);
        stop_mock(&pm);
        pthread_cond_destroy(&cl.cv);
        pthread_mutex_destroy(&cl.mu);
    }
}
