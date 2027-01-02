// Unit tests for Gui2NoadParser in libs/switchblade_host/mac/dict_mac.m.
// Run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror -Wl,-dead_strip \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework CoreServices tests/dict_mac_test.m -o /tmp/dict_mac_test \
//     && /tmp/dict_mac_test
#include "dict_mac.m"
#include <assert.h>
#include <stdio.h>

uint64_t switchblade_desktop_live_host(uint64_t host) { return host; }
void switchblade_desktop_notify_host(uint64_t host, int32_t menu_a) { (void)host; (void)menu_a; }

static Gui2NoadParser *parse_noad(NSString *query, NSString *body) {
    NSString *xml = [NSString stringWithFormat:
        @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        @"<html xmlns:d=\"http://www.apple.com/DTDs/DictionaryService-1.0.rng\"><body>%@</body></html>",
        body];
    NSData *data = [xml dataUsingEncoding:NSUTF8StringEncoding];
    assert(data != nil);
    Gui2NoadParser *np = [[Gui2NoadParser alloc] initWithQuery:query];
    NSXMLParser *p = [[NSXMLParser alloc] initWithData:data];
    p.delegate = np;
    BOOL ok = [p parse];
    assert(ok);
    return np;
}

static void test_phrase_exact_match(void) {
    NSString *runXml =
        @"<d:entry d:title=\"run\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">run </span></span>"
        @"<span class=\"subEntryBlock t_phrases\">"
        @"<span class=\"subEntry\"><span class=\"l x_xoh\">run an errand </span>"
        @"<span class=\"msDict\"><span class=\"df\">carry out an errand for someone.</span></span></span>"
        @"<span class=\"subEntry\"><span class=\"l x_xoh\">at someone's feet </span>"
        @"<span class=\"msDict\"><span class=\"df\">as someone's disciple</span></span></span>"
        @"<span class=\"subEntry\"><span class=\"l\">a shot in the dark </span>"
        @"<span class=\"msDict\"><span class=\"df\">a wild guess</span></span></span>"
        @"<span class=\"subEntry\"><span class=\"l x_xoh\">in the dark </span>"
        @"<span class=\"msDict\"><span class=\"df\">in a state of ignorance</span></span></span>"
        @"<span class=\"subEntry\"><span class=\"l\">kick the bucket </span>"
        @"<span class=\"msDict\"><span class=\"df\">die</span></span></span>"
        @"</span></d:entry>";

    assert(parse_noad(@"ran", runXml).matchedPhraseDef == nil);
    assert(parse_noad(@"feet", runXml).matchedPhraseDef == nil);
    assert([parse_noad(@"in the dark", runXml).matchedPhraseDef isEqualToString:@"in a state of ignorance"]);
    assert([parse_noad(@"Kick the Bucket", runXml).matchedPhraseDef isEqualToString:@"die"]);
    assert([parse_noad(@"run an errand", runXml).matchedPhraseDef isEqualToString:@"carry out an errand for someone."]);
}

static void test_pronunciation_fallback_and_skips(void) {
    // Headword-level pronunciation still wins.
    NSString *catXml =
        @"<d:entry d:title=\"cat\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">cat</span>"
        @"<span class=\"prx\"><span class=\"ph t_respell\">kat<d:prn/></span></span></span>"
        @"<span class=\"sg\"><span class=\"se1\"><span class=\"prx\"><span class=\"ph\">other</span></span></span></span>"
        @"</d:entry>";
    assert([parse_noad(@"cat", catXml).pronunciation isEqualToString:@"kat"]);

    // Part-of-speech pronunciation skips earlier inflection pronunciation (mice -> mīs).
    NSString *mouseXml =
        @"<d:entry d:title=\"mouse\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">mouse </span></span>"
        @"<span class=\"sg\"><span class=\"se1\"><span class=\"x_xdh\">"
        @"<span class=\"posg\"><span class=\"pos\">noun</span>"
        @"<span class=\"infg\">(plural mice <span class=\"prx\"><span class=\"ph t_respell\">mīs<d:prn/></span></span>)</span></span>"
        @"<span class=\"vg\">(<span class=\"ph\">skipvg</span>)</span>"
        @"<span class=\"prx\"><span class=\"ph t_respell\">mous<d:prn/></span></span>"
        @"</span></span></span></d:entry>";
    assert([parse_noad(@"mouse", mouseXml).pronunciation isEqualToString:@"mous"]);

    // Sense-level pronunciation (as in "use") is picked up when hg and x_xdh have none.
    NSString *useXml =
        @"<d:entry d:title=\"use\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">use </span></span>"
        @"<span class=\"sg\"><span class=\"se1\"><span class=\"posg x_xdh\"><span class=\"pos\">verb</span></span>"
        @"<span class=\"se2\"><span class=\"msDict\">"
        @"<span class=\"prx\"><span class=\"ph t_respell\">yo͞oz<d:prn/></span></span>"
        @"<span class=\"df\">employ</span>"
        @"</span></span></span></span></d:entry>";
    assert([parse_noad(@"use", useXml).pronunciation isEqualToString:@"yo͞oz"]);

    // Pronunciations inside notes, definitions, or examples are ignored.
    NSString *noteXml =
        @"<d:entry d:title=\"note\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">note</span></span>"
        @"<span class=\"sg\"><span class=\"se1\"><span class=\"msDict\">"
        @"<span class=\"df\">meaning <span class=\"ph\">skipdf</span></span>"
        @"<span class=\"eg\"><span class=\"ex\">ex <span class=\"ph\">skipeg</span></span></span>"
        @"<span class=\"note\"><span class=\"ph\">skipnote</span></span>"
        @"</span></span></span></d:entry>";
    assert(parse_noad(@"note", noteXml).pronunciation == nil);
}

static void test_pronunciation_separator_stripped(void) {
    NSString *helloXml =
        @"<d:entry d:title=\"hello\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">hello</span>"
        @"<span class=\"prx\">"
        @"<span class=\"ph t_respell\">həˈlō<d:prn/><span class=\"gp tg_ph\">, </span></span>"
        @"<span class=\"ph t_respell\">heˈlō<d:prn/></span>"
        @"</span></span>"
        @"<span class=\"sg\"><span class=\"se1\">"
        @"<span class=\"pos\">noun</span>"
        @"<span class=\"infg\">(<span class=\"ph\">a<span class=\"gp tg_ph\">, </span></span><span class=\"ph\">b</span>)</span>"
        @"<span class=\"msDict\"><span class=\"df\">a greeting</span></span>"
        @"</span></span></d:entry>";
    Gui2NoadParser *np = parse_noad(@"hello", helloXml);
    assert([np.pronunciation isEqualToString:@"həˈlō"]);
    assert(np.rows.count == 2);
    assert([np.rows[0] isEqualToString:@"POS\tnoun\t(a, b)"]);
}

static void test_example_leading_colon_stripped(void) {
    NSString *exXml =
        @"<d:entry d:title=\"run\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">run</span></span>"
        @"<span class=\"sg\"><span class=\"se1\"><span class=\"pos\">verb</span>"
        @"<span class=\"msDict\">"
        @"<span class=\"df\">move forcefully</span>"
        @"<span class=\"eg\"><span class=\"ex\"><span class=\"lbl\">:  </span>the tanker <span class=\"bold\">ran aground</span> at 3:00</span></span>"
        @"<span class=\"eg\"><span class=\"ex\"><span class=\"lbl\">:  </span>Dave has run 42 marathons</span></span>"
        @"</span></span></span>"
        @"<span class=\"subEntryBlock t_phrases\"><span class=\"subEntry\">"
        @"<span class=\"l\">run wild</span>"
        @"<span class=\"msDict\"><span class=\"df\">grow unchecked</span>"
        @"<span class=\"eg\"><span class=\"ex\"><span class=\"lbl\">:  </span>weeds ran wild</span></span>"
        @"</span></span></span></d:entry>";
    Gui2NoadParser *np = parse_noad(@"run", exXml);
    assert(np.rows.count == 2);
    NSArray<NSString *> *f = [np.rows[1] componentsSeparatedByString:@"\t"];
    assert(f.count == 7);
    assert([f[5] isEqualToString:@"the tanker ran aground at 3:00"]);
    assert([f[6] isEqualToString:@"Dave has run 42 marathons"]);
    assert(np.phraseRows.count == 1);
    NSArray<NSString *> *pf = [np.phraseRows[0] componentsSeparatedByString:@"\t"];
    assert(pf.count == 5);
    assert([pf[4] isEqualToString:@"weeds ran wild"]);
}

// #1286: exact-match homographs are all kept in order while lower-scoring cross-entries are skipped.
static void test_homograph_selection_and_merge(void) {
    NSArray<NSNumber *> *leadIdxs = dict_select_record_indices(
        @[@"", @"", @"lede"], @[@"lead", @"lead", @"lead"], @"lead");
    assert(([leadIdxs isEqualToArray:@[@0, @1]]));

    NSArray<NSNumber *> *bassIdxs = dict_select_record_indices(
        @[@"", @"", @""], @[@"bass", @"bass", @"bass"], @"bass");
    assert(([bassIdxs isEqualToArray:@[@0, @1, @2]]));

    // Non-exact matches keep only the single best record.
    NSArray<NSNumber *> *phraseIdxs = dict_select_record_indices(
        @[@"wild", @"other"], @[@"run wild", @"run wild"], @"run wild");
    assert(([phraseIdxs isEqualToArray:@[@0]]));

    NSString *lead1 =
        @"<d:entry d:title=\"lead\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">lead</span><span class=\"prx\"><span class=\"ph\">lēd</span></span></span>"
        @"<span class=\"sg\"><span class=\"se1\"><span class=\"pos\">verb</span>"
        @"<span class=\"msDict\"><span class=\"df\">cause a person to go with one</span></span>"
        @"</span></span></d:entry>";
    NSString *lead2 =
        @"<d:entry d:title=\"lead\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">lead</span><span class=\"prx\"><span class=\"ph\">led</span></span></span>"
        @"<span class=\"sg\"><span class=\"se1\"><span class=\"pos\">noun</span>"
        @"<span class=\"msDict\"><span class=\"df\">a heavy, bluish-gray, soft, ductile metal</span></span>"
        @"</span></span></d:entry>";
    Gui2NoadParser *p1 = parse_noad(@"lead", lead1);
    Gui2NoadParser *p2 = parse_noad(@"lead", lead2);
    NSString *merged = dict_format_ok_tsv(@"lead", @"lead", "Oxford American", @[p1, p2], @[]);
    assert([merged hasPrefix:@"DICT_V1\tOK\tOxford American\nHEAD\tlead\t\tlēd\t\n"]);
    assert([merged containsString:@"POS\tverb\t\nDEF\t\t0\t\tcause a person to go with one\t\t\n"]);
    assert([merged containsString:@"POS\tnoun\t\nDEF\t\t0\t\ta heavy, bluish-gray, soft, ductile metal\t\t\n"]);

    // Single-entry formatting stays unchanged.
    NSString *single = dict_format_ok_tsv(@"lead", @"lead", "Oxford American", @[p1], @[]);
    assert([single isEqualToString:
        @"DICT_V1\tOK\tOxford American\nHEAD\tlead\t\tlēd\t\n"
        @"POS\tverb\t\nDEF\t\t0\t\tcause a person to go with one\t\t\n"]);

    // Exercise the live system dictionary when installed.
    dict_ensure_init();
    if (g_noad) {
        NSArray<NSArray<NSString *> *> *cases = @[
            @[@"lead", @"metal"],
            @[@"bass", @"fish"],
            @[@"tear", @"eye"],
        ];
        for (NSArray<NSString *> *c in cases) {
            NSString *rows = dict_lookup_sync_ns(c[0]);
            bool hit = false;
            for (NSString *row in [rows componentsSeparatedByString:@"\n"]) {
                if ([row hasPrefix:@"DEF\t"] && [row containsString:c[1]]) { hit = true; break; }
            }
            assert(hit);
        }
    }
}

static Gui2OawtParser *parse_oawt(NSString *body) {
    NSString *xml = [NSString stringWithFormat:
        @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        @"<html xmlns:d=\"http://www.apple.com/DTDs/DictionaryService-1.0.rng\"><body>%@</body></html>",
        body];
    NSData *data = [xml dataUsingEncoding:NSUTF8StringEncoding];
    assert(data != nil);
    Gui2OawtParser *tp = [[Gui2OawtParser alloc] init];
    NSXMLParser *p = [[NSXMLParser alloc] initWithData:data];
    p.delegate = tp;
    BOOL ok = [p parse];
    assert(ok);
    return tp;
}

// #1849: inline etymology notes inside senses, phrases, and phrasal verbs must not replace the entry's ORIGIN.
static void test_etym_ignores_nested_notes(void) {
    NSString *xml =
        @"<d:entry d:title=\"love\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">love</span></span>"
        @"<span class=\"sg\"><span class=\"se1\"><span class=\"pos\">noun</span>"
        @"<span class=\"se2\"><span class=\"msDict\">"
        @"<span class=\"df\">a score of zero</span>"
        @"<span class=\"etym\">[from <span class=\"la\">French</span> <span class=\"ff\">l'oeuf</span>"
        @"<span class=\"ph\">skipetym</span>]</span>"
        @"</span></span></span></span>"
        @"<span class=\"subEntryBlock t_phrases\"><span class=\"subEntry\">"
        @"<span class=\"l\">for love</span>"
        @"<span class=\"msDict\"><span class=\"df\">without payment</span>"
        @"<span class=\"etym\">[phrase note <span class=\"ff\">skipphrase</span>]</span></span>"
        @"</span></span>"
        @"<span class=\"subEntryBlock t_phrasalVerbs\"><span class=\"subEntry\">"
        @"<span class=\"l\">love up</span>"
        @"<span class=\"msDict\"><span class=\"df\">hug warmly</span>"
        @"<span class=\"etym\">[pv note <span class=\"ff\">skippv</span>]</span></span>"
        @"</span></span>"
        @"<span class=\"etym x_xo0\">"
        @"<span class=\"gp x_xoLblBlk ty_label tg_etym\">ORIGIN </span>"
        @"<span class=\"x_xo1\"><span class=\"la\">Old English</span> <span class=\"ff\">lufu</span>, "
        @"related to <span class=\"la\">Latin</span> <span class=\"ff\">libet</span> "
        @"<span class=\"trans\">‘it is pleasing’</span>.</span>"
        @"</span>"
        @"<span class=\"etym x_xo0\">second origin <span class=\"ff\">skipsecond</span></span>"
        @"</d:entry>";
    Gui2NoadParser *np = parse_noad(@"love", xml);
    assert(np.pronunciation == nil);
    assert(np.etymRows.count == 1);
    assert([np.etymRows[0] isEqualToString:@"ETYM\t\tOld English lufu, related to Latin libet ‘it is pleasing’."]);
    assert(np.rootRows.count == 2);
    assert([np.rootRows[0] isEqualToString:@"ROOT\tOld English\tlufu\t"]);
    assert([np.rootRows[1] isEqualToString:@"ROOT\tLatin\tlibet\t‘it is pleasing’"]);
}

// #1850: homographs keep ETYM and ROOT paired to the single first entry that has an origin.
static void test_homograph_roots_not_mixed(void) {
    NSString *verbXml =
        @"<d:entry d:title=\"lead\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">lead</span></span>"
        @"<span class=\"etym x_xo0\"><span class=\"la\">Old English</span> <span class=\"ff\">lǣdan</span>, "
        @"related to <span class=\"la\">Dutch</span> <span class=\"ff\">leiden</span>.</span>"
        @"</d:entry>";
    NSString *metalXml =
        @"<d:entry d:title=\"lead\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">lead</span></span>"
        @"<span class=\"etym x_xo0\"><span class=\"la\">Old English</span> <span class=\"ff\">lēad</span>, "
        @"related to <span class=\"la\">Dutch</span> <span class=\"ff\">lood</span> "
        @"<span class=\"trans\">‘lead’</span>.</span>"
        @"</d:entry>";
    NSString *noEtymXml =
        @"<d:entry d:title=\"lead\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">lead</span></span>"
        @"</d:entry>";
    Gui2NoadParser *pv = parse_noad(@"lead", verbXml);
    Gui2NoadParser *pm = parse_noad(@"lead", metalXml);
    Gui2NoadParser *pn = parse_noad(@"lead", noEtymXml);

    NSString *tsv = dict_format_ok_tsv(@"lead", @"lead", "Oxford American", @[pv, pm], @[]);
    assert([tsv containsString:@"ETYM\t\tOld English lǣdan, related to Dutch leiden.\n"]);
    assert([tsv containsString:@"ROOT\tOld English\tlǣdan\t\n"]);
    assert([tsv containsString:@"ROOT\tDutch\tleiden\t\n"]);
    assert(![tsv containsString:@"lēad"]);
    assert(![tsv containsString:@"lood"]);

    // When the first homograph lacks an origin, fall through to the first one that has one.
    NSString *fallback = dict_format_ok_tsv(@"lead", @"lead", "Oxford American", @[pn, pm], @[]);
    assert([fallback containsString:@"ROOT\tOld English\tlēad\t\n"]);
    assert([fallback containsString:@"ROOT\tDutch\tlood\t‘lead’\n"]);
}

// #1851: OAWT phrase and phrasal-verb sub-entries must not leak synonyms under the headword's POS.
static void test_oawt_skips_phrase_subentries(void) {
    NSString *xml =
        @"<d:entry d:title=\"home\" class=\"entry\">"
        @"<span class=\"se1\"><span class=\"pos\">noun</span>"
        @"<span class=\"se2\"><span class=\"sn\">1</span>"
        @"<span class=\"msThes\"><span class=\"synGroup\">"
        @"<span class=\"syn t_core\">residence<span class=\"gp tg_syn\">, </span></span>"
        @"<span class=\"syn\">dwelling</span>"
        @"</span></span></span></span>"
        @"<span class=\"se1\"><span class=\"pos\">verb</span>"
        @"<span class=\"msThes\"><span class=\"synGroup\">"
        @"<span class=\"syn\">return</span>"
        @"</span></span></span>"
        @"<span class=\"subEntryBlock x_xo0 t_phrases\">"
        @"<span class=\"gp x_xoLblBlk ty_label tg_subEntryBlock\">PHRASES </span>"
        @"<span class=\"subEntry x_xo1\"><span class=\"l x_xoh\">nothing to write home about</span>"
        @"<span class=\"msThes\"><span class=\"synGroup\">"
        @"<span class=\"syn\">mediocre</span>"
        @"</span><span class=\"ant\">remarkable</span></span></span>"
        @"</span>"
        @"<span class=\"subEntryBlock x_xo0 t_phrasalVerbs\">"
        @"<span class=\"subEntry x_xo1\"><span class=\"l\">home in on</span>"
        @"<span class=\"msThes\"><span class=\"synGroup\"><span class=\"syn\">focus on</span></span></span></span>"
        @"</span>"
        @"<span class=\"feature t_wordLinks\">"
        @"<span class=\"feature-body\">domestic: relating to the home</span>"
        @"</span>"
        @"</d:entry>";
    Gui2OawtParser *tp = parse_oawt(xml);
    NSString *joined = [tp.rows componentsJoinedByString:@"\n"];
    assert([joined containsString:@"SYN\t0\t1\t\tresidence"]);
    assert([joined containsString:@"SYN\t0\t0\t\tdwelling"]);
    assert([joined containsString:@"SYN\t0\t0\t\treturn"]);
    assert(![joined containsString:@"mediocre"]);
    assert(![joined containsString:@"remarkable"]);
    assert(![joined containsString:@"focus on"]);
    assert([joined containsString:@"NOTE\tWORD_LINK\tWord Links\tdomestic: relating to the home"]);
}

// #1852: cross-reference definitions (xrg with d:def) are emitted with trailing ":" stripped.
static void test_xrg_cross_ref_definitions(void) {
    NSString *xml =
        @"<d:entry d:title=\"flu\" class=\"entry\">"
        @"<span class=\"hg\"><span class=\"hw\">flu</span></span>"
        @"<span class=\"sg\">"
        @"<span class=\"se1\"><span class=\"pos\">noun</span>"
        @"<span class=\"msDict\">"
        @"<span d:def=\"1\" class=\"xrg\">short for <span class=\"xr\"><a>influenza</a></span>"
        @"<span class=\"gp tg_xrg\">:</span><d:def/></span>"
        @"<span class=\"eg\"><span class=\"ex\"> I had a bad case of the flu</span></span>"
        @"</span></span>"
        @"<span class=\"se1\"><span class=\"pos\">adverb</span>"
        @"<span class=\"msDict\">"
        @"<span d:def=\"2\" class=\"xrg\">nonstandard spelling of <span class=\"xr\"><a>through</a></span><d:def/></span>"
        @"</span></span>"
        @"<span class=\"se1\"><span class=\"pos\">verb</span>"
        @"<span class=\"msDict\">"
        @"<span class=\"xrg\">Compare with cold</span>"
        @"<span d:def=\"0\" class=\"xrg\">ignored zero</span>"
        @"</span></span>"
        @"</span>"
        @"<span class=\"etym x_xo0\">see <span class=\"xrg\">influenza</span></span>"
        @"</d:entry>";
    Gui2NoadParser *np = parse_noad(@"flu", xml);
    assert(np.rows.count == 4);
    assert([np.rows[0] isEqualToString:@"POS\tnoun\t"]);
    assert([np.rows[1] isEqualToString:@"DEF\t\t0\t\tshort for influenza\tI had a bad case of the flu\t"]);
    assert([np.rows[2] isEqualToString:@"POS\tadverb\t"]);
    assert([np.rows[3] isEqualToString:@"DEF\t\t0\t\tnonstandard spelling of through\t\t"]);
}

// #1880: exact headword match inside a parent entry beats an untitled closed-compound noun.
static void test_phrasal_verb_record_scoring(void) {
    NSArray<NSNumber *> *pickFirst = dict_select_record_indices(
        @[@"pick", @""], @[@"pick up", @"pickup"], @"pick up");
    assert(([pickFirst isEqualToArray:@[@0]]));

    NSArray<NSNumber *> *nounFirst = dict_select_record_indices(
        @[@"", @"take"], @[@"takeoff", @"take off"], @"take off");
    assert(([nounFirst isEqualToArray:@[@1]]));

    NSArray<NSNumber *> *closed = dict_select_record_indices(
        @[@"pick", @""], @[@"pick up", @"pickup"], @"pickup");
    assert(([closed isEqualToArray:@[@1]]));
}

// #1915: OAWT notes omit repeated feature titles/labels and boilerplate captions.
static void test_oawt_notes_strip_title_and_caption(void) {
    NSString *xml =
        @"<d:entry d:title=\"job\" class=\"entry\">"
        @"<span class=\"feature t_wordLinks\">"
        @"<span class=\"feature-title\"><span class=\"gp ty_label tg_feature\">WORD LINKS </span></span>"
        @"<span class=\"feature-body\">"
        @"<span class=\"list\"><span class=\"item t_related\">murine: relating to mice </span></span>"
        @"<span class=\"list\"><span class=\"item t_related\">musophobia: fear of mice</span></span>"
        @"</span>"
        @"<span class=\"feature-caption\">Word Links sections supply related words.</span>"
        @"</span>"
        @"<span class=\"feature t_rightWord\">"
        @"<span class=\"gp ty_label\">CHOOSE THE RIGHT WORD </span>"
        @"<span class=\"feature-body\">"
        @"<span class=\"heading\">job, task, chore, duty </span>"
        @"<span class=\"list\"><span class=\"item\">See <a>task</a></span></span>"
        @"</span>"
        @"<span class=\"feature-caption\">These notes show fine distinctions.</span>"
        @"</span>"
        @"</d:entry>";
    Gui2OawtParser *tp = parse_oawt(xml);
    assert(tp.rows.count == 2);
    assert([tp.rows[0] isEqualToString:@"NOTE\tWORD_LINK\tWord Links\tmurine: relating to mice musophobia: fear of mice"]);
    assert([tp.rows[1] isEqualToString:@"NOTE\tRIGHT_WORD\tjob, task, chore, duty\tSee task"]);
}
int main(void) {
    @autoreleasepool {
        test_phrase_exact_match();
        test_pronunciation_fallback_and_skips();
        test_pronunciation_separator_stripped();
        test_example_leading_colon_stripped();
        test_homograph_selection_and_merge();
        test_etym_ignores_nested_notes();
        test_homograph_roots_not_mixed();
        test_oawt_skips_phrase_subentries();
        test_xrg_cross_ref_definitions();
        test_phrasal_verb_record_scoring();
        test_oawt_notes_strip_title_and_caption();
        printf("dict_mac_test: ok\n");
    }
    return 0;
}
