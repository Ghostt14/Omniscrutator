// Embedded app icon PNGs for Windows builds.
//
// The Windows in-app updater replaces only switchblade.exe, so installs upgraded
// from older releases may lack newer PNGs under <exe>\icons\. Embedding the
// shipped PNGs via C23 #embed lets icons_win.c materialize any missing file on
// demand without changing the single-executable update artifact.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct SbwEmbeddedAppIcon {
    const char    *stem;
    const uint8_t *data;
    size_t         len;
} SbwEmbeddedAppIcon;

static const uint8_t k_sbw_icon_vamp[] = {
#embed "../../../assets/icons/vamp.png"
};
static const uint8_t k_sbw_icon_vamp_blood[] = {
#embed "../../../assets/icons/vamp-blood.png"
};
static const uint8_t k_sbw_icon_velvet[] = {
#embed "../../../assets/icons/velvet.png"
};
static const uint8_t k_sbw_icon_velvet_blood[] = {
#embed "../../../assets/icons/velvet-blood.png"
};
static const uint8_t k_sbw_icon_comb[] = {
#embed "../../../assets/icons/comb.png"
};
static const uint8_t k_sbw_icon_spork[] = {
#embed "../../../assets/icons/spork.png"
};
static const uint8_t k_sbw_icon_bubble_wand[] = {
#embed "../../../assets/icons/bubble-wand.png"
};
static const uint8_t k_sbw_icon_tulip[] = {
#embed "../../../assets/icons/tulip.png"
};

static const SbwEmbeddedAppIcon k_sbw_embedded_app_icons[] = {
    { "vamp",         k_sbw_icon_vamp,         sizeof(k_sbw_icon_vamp) },
    { "vamp-blood",   k_sbw_icon_vamp_blood,   sizeof(k_sbw_icon_vamp_blood) },
    { "velvet",       k_sbw_icon_velvet,       sizeof(k_sbw_icon_velvet) },
    { "velvet-blood", k_sbw_icon_velvet_blood, sizeof(k_sbw_icon_velvet_blood) },
    { "comb",         k_sbw_icon_comb,         sizeof(k_sbw_icon_comb) },
    { "spork",        k_sbw_icon_spork,        sizeof(k_sbw_icon_spork) },
    { "bubble-wand",  k_sbw_icon_bubble_wand,  sizeof(k_sbw_icon_bubble_wand) },
    { "tulip",        k_sbw_icon_tulip,        sizeof(k_sbw_icon_tulip) },
};

static inline bool sbw_ascii_eq_ci(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

static inline const SbwEmbeddedAppIcon *sbw_lookup_embedded_app_icon(const char *stem) {
    if (!stem || !stem[0]) return NULL;
    size_t n = sizeof(k_sbw_embedded_app_icons) / sizeof(k_sbw_embedded_app_icons[0]);
    for (size_t i = 0u; i < n; i++) {
        if (sbw_ascii_eq_ci(stem, k_sbw_embedded_app_icons[i].stem)) {
            return &k_sbw_embedded_app_icons[i];
        }
    }
    return NULL;
}
