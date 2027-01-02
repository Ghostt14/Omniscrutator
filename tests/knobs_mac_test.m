// Headless unit tests for Glass Studio's named-preset TSV parser, ID bit-packing, and sizing.
#import <Cocoa/Cocoa.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "knobs_presets.h"

@implementation Gui2KnobSavedPreset
@end

int main(void) {
    @autoreleasepool {
        // 10-bit preset ID mask stays disjoint from Light bit (10) and Windows backdrop bits (14..16).
        assert(KNOB_PRESET_ID_MASK == 0x3FFu);
        assert((KNOB_PRESET_ID_MASK & KNOB_LIGHT_APPEARANCE_BIT) == 0u);
        assert((KNOB_PRESET_ID_MASK & (7u << 14)) == 0u);

        uint32_t word = 1023u | KNOB_LIGHT_APPEARANCE_BIT | (2u << 14);
        assert(knobs_preset_id_from_word(word) == 1023u);
        uint32_t cleared = knobs_clear_preset_id(word);
        assert(knobs_preset_id_from_word(cleared) == 0u);
        assert((cleared & KNOB_LIGHT_APPEARANCE_BIT) != 0u);
        assert(((cleared >> 14) & 7u) == 2u);

        // Bit 24 marks an explicit RGB so pure black #000000 stays distinct from unset 0.
        assert(knobs_unpack_rgb(0u, 0x0E0E0Eu) == 0x0E0E0Eu);
        assert(knobs_pack_rgb(0x000000u) == KNOB_RGB_SET_BIT);
        assert(knobs_unpack_rgb(knobs_pack_rgb(0x000000u), 0x0E0E0Eu) == 0x000000u);
        assert(knobs_unpack_rgb(knobs_pack_rgb(0x000000u), 0xF2F2F2u) == 0x000000u);
        assert(knobs_unpack_rgb(knobs_pack_rgb(0x010203u), 0x0E0E0Eu) == 0x010203u);
        assert((knobs_pack_rgb(kTintSwatches[0].fill_rgb) & KNOB_RGB_MASK) == kTintSwatches[0].fill_rgb);

        // Saved ID classification: 4..9 and 16..1023 only.
        assert(!knobs_is_saved_preset_id(0u));
        assert(!knobs_is_saved_preset_id(1u));
        assert(!knobs_is_saved_preset_id(3u));
        assert(knobs_is_saved_preset_id(4u));
        assert(knobs_is_saved_preset_id(9u));
        assert(!knobs_is_saved_preset_id(10u));
        assert(!knobs_is_saved_preset_id(11u));
        assert(!knobs_is_saved_preset_id(12u));
        assert(!knobs_is_saved_preset_id(15u));
        assert(knobs_is_saved_preset_id(16u));
        assert(knobs_is_saved_preset_id(1023u));
        assert(!knobs_is_saved_preset_id(1024u));

        // TSV parsing handles legacy 4..9, IDs >= 16, UTF-8, CRLF, and skips invalid/duplicate rows.
        const char *tsv =
            "4\tCustom 1\n"
            "6\tCustom 3\r\n"
            "1\tBuiltInRejected\n"
            "12\tRetiredRejected\n"
            "16\tLate Night\n"
            "16\tDuplicateRejected\n"
            "1023\tCafé Noir\n"
            "1024\tTooHigh\n"
            "17\t   \n"
            "18\tExtra\tTab\n"
            "bad\tName\n";
        NSArray<Gui2KnobSavedPreset *> *list = knobs_parse_presets_tsv((const uint8_t *)tsv, strlen(tsv));
        assert(list.count == 4);
        assert(list[0].presetId == 4u && [list[0].name isEqualToString:@"Custom 1"]);
        assert(list[1].presetId == 6u && [list[1].name isEqualToString:@"Custom 3"]);
        assert(list[2].presetId == 16u && [list[2].name isEqualToString:@"Late Night"]);
        assert(list[3].presetId == 1023u && [list[3].name isEqualToString:@"Café Noir"]);

        // Empty/NULL/invalid UTF-8 returns an empty array.
        assert(knobs_parse_presets_tsv(NULL, 0).count == 0);
        const uint8_t bad_utf8[2] = { 0xFFu, 0xFEu };
        assert(knobs_parse_presets_tsv(bad_utf8, sizeof(bad_utf8)).count == 0);

        // Next default name skips existing Custom N (case-insensitive).
        assert([knobs_next_default_name(list) isEqualToString:@"Custom 2"]);
        assert(knobs_find_preset(list, 1023u) == list[3]);
        assert(knobs_find_preset(list, 99u) == nil);

        // Parser caps at KNOB_MAX_SAVED_PRESETS.
        NSMutableString *many = [NSMutableString string];
        for (uint32_t i = 0; i < KNOB_MAX_SAVED_PRESETS + 10u; i++) {
            [many appendFormat:@"%u\tPreset %u\n", 16u + i, i];
        }
        NSData *manyData = [many dataUsingEncoding:NSUTF8StringEncoding];
        assert(knobs_parse_presets_tsv(manyData.bytes, manyData.length).count == KNOB_MAX_SAVED_PRESETS);

        // Scroll height grows smoothly from 0 to 4 rows (8 presets) and caps thereafter.
        assert(knobs_saved_scroll_height(0) == 0.0);
        assert(knobs_saved_scroll_height(1) == 21.0);
        assert(knobs_saved_scroll_height(2) == 21.0);
        assert(knobs_saved_scroll_height(3) == 46.0);
        assert(knobs_saved_scroll_height(8) == 96.0);
        assert(knobs_saved_scroll_height(15) == 96.0);
        assert(knobs_saved_content_height(15) > knobs_saved_scroll_height(15));

        printf("knobs_mac_test: OK\n");
    }
    return 0;
}
