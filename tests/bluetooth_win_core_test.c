// clang -std=c23 -O2 -Wall -Wextra -Werror tests/bluetooth_win_core_test.c -o .build/bluetooth_win_core_test
// Pure unit tests for Windows Bluetooth LE address parsing and dual-mode merging (#1339).
#include <assert.h>
#include <stdio.h>
#include <wchar.h>

#include "../libs/switchblade_host/win/bluetooth_win_core.h"

int main(void) {
    uint64_t addr = 0u;

    // DEVPKEY_Bluetooth_DeviceAddress formats.
    assert(bt_parse_addr_w(L"F44EFD00C255", &addr) && addr == 0xF44EFD00C255ULL);
    assert(bt_parse_addr_w(L"  f4:4e:fd:00:c2:55 \n", &addr) && addr == 0xF44EFD00C255ULL);
    assert(bt_parse_addr_w(L"00-11-22-33-44-01", &addr) && addr == 0x001122334401ULL);
    assert(!bt_parse_addr_w(L"000000000000", &addr));
    assert(!bt_parse_addr_w(L"F4::4E:FD:00:C2:55", &addr));
    assert(!bt_parse_addr_w(L"F44E:FD:00:C2:55", &addr));
    assert(!bt_parse_addr_w(L"F4:4E-FD:00:C2:55", &addr));
    assert(!bt_parse_addr_w(L"F4:4EFD:00:C2:55", &addr));
    assert(!bt_parse_addr_w(L"F44EFD00C25", &addr));
    assert(!bt_parse_addr_w(L"F44EFD00C2550", &addr));
    assert(!bt_parse_addr_w(L"F44EFD00C25G", &addr));
    assert(!bt_parse_addr_w(L"F44EFD00C255 x", &addr));
    assert(!bt_parse_addr_w(NULL, &addr));

    // Instance IDs for BTHENUM, BTHLE, and BTHLEDevice (GUID suffix must be ignored).
    assert(bt_instance_addr(L"BTHLE\\Dev_c4a1b2c3d4e5\\8&1234&0&c4a1b2c3d4e5", &addr) &&
           addr == 0xC4A1B2C3D4E5ULL);
    assert(bt_instance_addr(
        L"BTHLEDevice\\{0000180f-0000-1000-8000-00805f9b34fb}_Dev_VID&02046d_PID&b023_c4a1b2c3d4e5\\9&1",
        &addr) && addr == 0xC4A1B2C3D4E5ULL);
    assert(bt_instance_addr(L"BTHENUM\\{0000111e-0000-1000-8000-00805f9b34fb}_LOCALMFG&0002\\7&a&0&001122334401_C00000000",
                            &addr) && addr == 0x001122334401ULL);
    assert(!bt_instance_addr(L"BTHLE\\{0000180f-0000-1000-8000-00805f9b34fb}", &addr));

    // FILETIME to Unix epoch seconds.
    assert(bt_epoch_from_ft100ns(0u) == 0);
    assert(bt_epoch_from_ft100ns(116444736000000000ULL) == 0);
    assert(bt_epoch_from_ft100ns(116444736000000000ULL + 1700000000ULL * 10000000ULL) == 1700000000LL);

    // Classic + LE + dual-mode deduplication.
    BtWinFact facts[BT_WIN_MAX_ITEMS] = { 0 };
    size_t n = 0u;
    bt_fact_upsert(facts, &n, 0x112233445566ULL, L"  Work Headset ", 0x240404u, 0, 100);
    bt_fact_upsert(facts, &n, 0xAABBCCDDEEFFULL, L"MX Master 3S", 0u, 1, 200);
    // Dual-mode entry for the headset seen over LE as connected and newer: merges in place.
    bt_fact_upsert(facts, &n, 0x112233445566ULL, L"Work Headset LE", 0u, 1, 300);
    // Invalid addresses are ignored.
    bt_fact_upsert(facts, &n, 0u, L"Zero", 0u, 1, 0);
    bt_fact_upsert(facts, &n, 0x1000000000000ULL, L"TooBig", 0u, 1, 0);
    assert(n == 2u);
    assert(wcscmp(facts[0].name, L"Work Headset") == 0);
    assert(facts[0].cod == 0x240404u);
    assert(facts[0].connected == 1);
    assert(facts[0].recent_s == 300);
    assert(wcscmp(facts[1].name, L"MX Master 3S") == 0);
    assert(facts[1].connected == 1);

    // Empty name and zero CoD are filled when a second record supplies them.
    bt_fact_upsert(facts, &n, 0x010203040506ULL, L"   ", 0u, 0, 50);
    bt_fact_upsert(facts, &n, 0x010203040506ULL, L"Slim Pen", 0x000500u, 0, 10);
    assert(n == 3u);
    assert(wcscmp(facts[2].name, L"Slim Pen") == 0);
    assert(facts[2].cod == 0x000500u);
    assert(facts[2].recent_s == 50);

    // Capacity cap.
    for (uint64_t i = 0u; i < 100u; i++) {
        bt_fact_upsert(facts, &n, 0x200000000000ULL + i, L"Dev", 0u, 0, 0);
    }
    assert(n == BT_WIN_MAX_ITEMS);

    printf("bluetooth_win_core_test: ok\n");
    return 0;
}
