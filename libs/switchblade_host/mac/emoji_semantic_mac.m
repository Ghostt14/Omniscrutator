// Offline on-device semantic emoji matcher for switchblade (libs/switchblade_host/mac/emoji_semantic_mac.m).
// - switchblade_mac_emoji_semantic_init copies the `<idx>\t<description>\n` catalog once, then warms an
//   L2-normalized NLEmbedding sentence matrix on a serial QOS_CLASS_UTILITY queue (zero main-thread work),
//   caches it 0600 under ~/Library/Caches/Switchblade, and posts SWITCHBLADE_MENU_EMOJI_SEMANTIC_READY.
// - switchblade_mac_emoji_semantic_query never waits: it answers 0 bytes until warm, for gibberish (no
//   query word in the English word-embedding vocabulary) and for stopword-only queries. Otherwise it runs
//   one sentence vector, one vDSP matrix-vector product, a word-neighbor lexical boost, and a z-score gate.
// - NLEmbedding is not thread-safe: the warm queue owns it until g_sem_ready flips, then only the caller
//   (Blood's main thread) touches it, behind a try-lock so a stray concurrent call returns 0 instead.
#if !__has_feature(objc_arc)
#error "libs/switchblade_host/mac requires -fobjc-arc"
#endif
#import <Foundation/Foundation.h>
#import <NaturalLanguage/NaturalLanguage.h>
#import <Accelerate/Accelerate.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <unistd.h>
#include "switchblade_internal.h"
#include "switchblade_mac_util.h"

#define SEM_MIN_QUERY_BYTES 3u
#define SEM_MAX_QUERY_BYTES 160u
#define SEM_MAX_HITS 12u
#define SEM_CACHE_MAGIC 0x31454253u // "SBE1"
// Calibrated on macOS 15+ against natural phrases and gibberish: a row qualifies on semantics alone
// at 3.6 standard deviations above the query's mean score, or at 2.6 when it also shares a word (or
// a close word-embedding neighbor) with the query.
static const float SEM_Z_STRONG = 3.6f;
static const float SEM_Z_LEXICAL = 2.6f;
static const float SEM_LEX_WEIGHT = 0.15f;
static const NSUInteger SEM_NEIGHBORS = 12u;
static const double SEM_NEIGHBOR_MIN = 0.3;
static const float SEM_NEIGHBOR_SCALE = 0.8f;

static _Atomic bool g_sem_started = false;
static _Atomic bool g_sem_ready = false;
static pthread_mutex_t g_sem_mu = PTHREAD_MUTEX_INITIALIZER;
static NLEmbedding *g_sem_emb = nil;
static NLEmbedding *g_sem_words = nil;
static NSDictionary<NSString *, NSIndexSet *> *g_sem_tokens = nil;
static NSSet<NSString *> *g_sem_stop = nil;
static NLTokenizer *g_sem_tok = nil;
static NSData *g_sem_mapped = nil;
static const float *g_sem_mat = NULL;
static const uint32_t *g_sem_idx = NULL;
static float *g_sem_q = NULL;
static float *g_sem_score = NULL;
static float *g_sem_lex = NULL;
static float *g_sem_wbest = NULL;
static NSUInteger g_sem_n = 0;
static NSUInteger g_sem_dim = 0;
static NSString *g_sem_last_q = nil;
static NSData *g_sem_last_out = nil;

static NSCharacterSet *sem_split_set(void) {
    return [[NSCharacterSet alphanumericCharacterSet] invertedSet];
}

static NSString *sem_cache_dir(void) {
    return [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Caches/Switchblade"];
}

// One cache file per catalog text, embedding dimension/revision and OS build, so an OS update that
// ships a new embedding model can never serve stale vectors.
static NSString *sem_cache_path(NSData *tsv, NLEmbedding *emb) {
    uint64_t h = g2_fnv1a64_update(G2_FNV1A64_INIT, tsv.bytes, tsv.length);
    uint64_t meta[2] = { (uint64_t)emb.dimension, (uint64_t)emb.revision };
    h = g2_fnv1a64_update(h, meta, sizeof(meta));
    const char *os = [[NSProcessInfo processInfo] operatingSystemVersionString].UTF8String ?: "";
    h = g2_fnv1a64_update(h, os, strlen(os));
    return [sem_cache_dir() stringByAppendingPathComponent:[NSString stringWithFormat:@"emoji-semantic-%016llx.bin", (unsigned long long)h]];
}

static NSData *sem_cache_load(NSString *path, NSUInteger dim, NSUInteger max_rows,
                              const float **out_mat, const uint32_t **out_idx, NSUInteger *out_n) {
    NSData *d = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:nil];
    if (!d || d.length < 16u) return nil;
    const uint8_t *base = (const uint8_t *)d.bytes;
    if (((uintptr_t)base & 3u) != 0u) return nil;
    const uint32_t *hdr = (const uint32_t *)(const void *)base;
    NSUInteger n = hdr[2];
    if (hdr[0] != SEM_CACHE_MAGIC || hdr[1] != dim || n == 0 || n > max_rows) return nil;
    if (dim == NSUIntegerMax || n > (NSUIntegerMax - 16u) / 4u / (dim + 1u)) return nil;
    if (d.length != 16u + n * 4u + n * dim * 4u) return nil;
    // 16 and 16 + n * 4 preserve 4-byte alignment; vDSP_mmul accepts 4-byte-aligned const float *.
    *out_idx = (const uint32_t *)(const void *)(base + 16u);
    *out_mat = (const float *)(const void *)(base + 16u + n * 4u);
    *out_n = n;
    return d;
}

static void sem_cache_store(NSString *path, NSUInteger dim, NSUInteger n, const float *mat, const uint32_t *idx) {
    NSString *dir = sem_cache_dir();
    [[NSFileManager defaultManager] createDirectoryAtPath:dir withIntermediateDirectories:YES
                                               attributes:@{ NSFilePosixPermissions: @0700 } error:nil];
    for (NSString *name in [[NSFileManager defaultManager] contentsOfDirectoryAtPath:dir error:nil] ?: @[]) {
        if ([name hasPrefix:@"emoji-semantic-"]) unlink([dir stringByAppendingPathComponent:name].fileSystemRepresentation);
    }
    NSString *tmp = [path stringByAppendingFormat:@".%d.tmp", getpid()];
    int fd = open(tmp.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    uint32_t hdr[4] = { SEM_CACHE_MAGIC, (uint32_t)dim, (uint32_t)n, 0u };
    bool ok = write(fd, hdr, sizeof(hdr)) == (ssize_t)sizeof(hdr) &&
              write(fd, idx, n * 4u) == (ssize_t)(n * 4u) &&
              write(fd, mat, n * dim * 4u) == (ssize_t)(n * dim * 4u);
    close(fd);
    if (!ok || rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation) != 0) unlink(tmp.fileSystemRepresentation);
}

// L2-normalize `row` in place; false when the vector is (near) zero.
static bool sem_normalize(float *row, NSUInteger dim) {
    float sq = 0.0f;
    vDSP_svesq(row, 1, &sq, dim);
    if (!(sq > 1e-12f)) return false;
    float inv = 1.0f / sqrtf(sq);
    vDSP_vsmul(row, 1, &inv, row, 1, dim);
    return true;
}

static void sem_warm(NSData *tsv, uint64_t host) {
    @autoreleasepool {
        NLEmbedding *emb = [NLEmbedding sentenceEmbeddingForLanguage:NLLanguageEnglish];
        NLEmbedding *words = [NLEmbedding wordEmbeddingForLanguage:NLLanguageEnglish];
        if (!emb || !words || emb.dimension == 0) return;
        NSString *text = [[NSString alloc] initWithData:tsv encoding:NSUTF8StringEncoding];
        if (!text) return;
        NSMutableArray<NSString *> *descs = [NSMutableArray array];
        NSMutableData *ids = [NSMutableData data];
        for (NSString *line in [text componentsSeparatedByString:@"\n"]) {
            NSRange tab = [line rangeOfString:@"\t"];
            if (tab.location == NSNotFound || tab.location == 0) continue;
            long long v = [[line substringToIndex:tab.location] longLongValue];
            NSString *desc = [[line substringFromIndex:NSMaxRange(tab)] lowercaseString];
            if (v < 0 || v > UINT32_MAX || desc.length == 0) continue;
            uint32_t id32 = (uint32_t)v;
            [ids appendBytes:&id32 length:4];
            [descs addObject:desc];
        }
        NSUInteger rows = descs.count, dim = emb.dimension;
        if (rows == 0) return;
        NSString *cache = sem_cache_path(tsv, emb);
        NSUInteger n = 0;
        const float *mat = NULL;
        const uint32_t *idx = NULL;
        float *owned_mat = NULL;
        uint32_t *owned_idx = NULL;
        NSData *mapped = sem_cache_load(cache, dim, rows, &mat, &idx, &n);
        if (!mapped) {
            owned_mat = calloc(rows * dim, sizeof(float));
            owned_idx = calloc(rows, sizeof(uint32_t));
            if (!owned_mat || !owned_idx) { free(owned_mat); free(owned_idx); return; }
            const uint32_t *all = (const uint32_t *)ids.bytes;
            for (NSUInteger i = 0; i < rows; i++) {
                @autoreleasepool {
                    float *row = owned_mat + n * dim;
                    if ([emb getVector:row forString:descs[i]] && sem_normalize(row, dim)) owned_idx[n++] = all[i];
                }
            }
            if (n == 0) { free(owned_mat); free(owned_idx); return; }
            sem_cache_store(cache, dim, n, owned_mat, owned_idx);
            NSUInteger mapped_n = 0;
            mapped = sem_cache_load(cache, dim, rows, &mat, &idx, &mapped_n);
            if (mapped && mapped_n == n) {
                free(owned_mat); owned_mat = NULL;
                free(owned_idx); owned_idx = NULL;
            } else {
                mapped = nil;
                mat = owned_mat;
                idx = owned_idx;
            }
        }
        // Token -> matrix rows, for the lexical boost. Rows follow `idx`, so map catalog index -> description.
        NSMutableDictionary<NSNumber *, NSString *> *by_id = [NSMutableDictionary dictionaryWithCapacity:rows];
        const uint32_t *all = (const uint32_t *)ids.bytes;
        for (NSUInteger i = 0; i < rows; i++) by_id[@(all[i])] = descs[i];
        NSMutableDictionary<NSString *, NSMutableIndexSet *> *tokens = [NSMutableDictionary dictionaryWithCapacity:8192];
        NSCharacterSet *split = sem_split_set();
        for (NSUInteger r = 0; r < n; r++) {
            for (NSString *t in [by_id[@(idx[r])] componentsSeparatedByCharactersInSet:split]) {
                if (t.length < 2) continue;
                NSMutableIndexSet *set = tokens[t];
                if (!set) { set = [NSMutableIndexSet indexSet]; tokens[t] = set; }
                [set addIndex:r];
            }
        }
        float *q_buf = calloc(dim, sizeof(float));
        float *score_buf = calloc(n, sizeof(float));
        float *lex_buf = calloc(n, sizeof(float));
        float *wbest_buf = calloc(n, sizeof(float));
        if (!q_buf || !score_buf || !lex_buf || !wbest_buf) {
            free(q_buf); free(score_buf); free(lex_buf); free(wbest_buf);
            free(owned_mat); free(owned_idx);
            return;
        }
        g_sem_emb = emb;
        g_sem_words = words;
        g_sem_tokens = tokens;
        g_sem_stop = [NSSet setWithArray:@[
            @"the", @"and", @"for", @"with", @"that", @"this", @"from", @"into", @"onto", @"about", @"just", @"very",
            @"some", @"any", @"are", @"was", @"were", @"been", @"being", @"have", @"has", @"had", @"its", @"our",
            @"your", @"their", @"his", @"her", @"she", @"him", @"they", @"them", @"you", @"not", @"but", @"too",
            @"feel", @"feeling", @"feels", @"really", @"what", @"when", @"while", @"who", @"how", @"why", @"get", @"got",
        ]];
        g_sem_tok = [[NLTokenizer alloc] initWithUnit:NLTokenUnitWord];
        g_sem_mapped = mapped;
        g_sem_mat = mat;
        g_sem_idx = idx;
        g_sem_n = n;
        g_sem_dim = dim;
        g_sem_q = q_buf;
        g_sem_score = score_buf;
        g_sem_lex = lex_buf;
        g_sem_wbest = wbest_buf;
        atomic_store_explicit(&g_sem_ready, true, memory_order_release);
        if (host != 0uLL) switchblade_post_oc_ready((void *)(uintptr_t)host, SWITCHBLADE_MENU_EMOJI_SEMANTIC_READY);
    }
}

uint64_t switchblade_mac_emoji_semantic_init(uint64_t host, const uint8_t *tsv, uint64_t tsv_len) {
    if (!tsv || tsv_len == 0) return 0uLL;
    bool expected = false;
    if (!atomic_compare_exchange_strong(&g_sem_started, &expected, true)) return 1uLL;
    @autoreleasepool {
        NSData *copy = [NSData dataWithBytes:tsv length:(NSUInteger)tsv_len];
        dispatch_queue_t q = g2_serial_queue("com.anomaly.switchblade.emoji-semantic", QOS_CLASS_UTILITY);
        dispatch_async(q, ^{ sem_warm(copy, host); });
    }
    return 1uLL;
}

static bool sem_is_known_word(NSString *w) {
    return [g_sem_words containsString:w] || [g_sem_words containsString:w.capitalizedString];
}

// Lowercase content words worth matching, or nil when the query reads as gibberish (fewer than half of
// its words are English) or holds no content word at all.
static NSArray<NSString *> *sem_content_words(NSString *q) {
    g_sem_tok.string = q;
    __block NSUInteger alpha = 0, known = 0, known_content = 0;
    NSMutableArray<NSString *> *content = [NSMutableArray array];
    NSCharacterSet *letters = [NSCharacterSet letterCharacterSet];
    [g_sem_tok enumerateTokensInRange:NSMakeRange(0, q.length) usingBlock:^(NSRange r, NLTokenizerAttributes attrs, BOOL *stop) {
        (void)attrs; (void)stop;
        NSString *w = [q substringWithRange:r];
        if ([w rangeOfCharacterFromSet:letters].location == NSNotFound) return;
        alpha++;
        bool is_known = sem_is_known_word(w);
        if (is_known) known++;
        if (w.length >= 3 && ![g_sem_stop containsObject:w]) {
            [content addObject:w];
            if (is_known) known_content++;
        }
    }];
    if (known_content == 0 || known * 2u < alpha) return nil;
    return content;
}

static void sem_lexical_boost(NSArray<NSString *> *content) {
    vDSP_vclr(g_sem_lex, 1, g_sem_n);
    for (NSString *w in content) {
        NSMutableDictionary<NSString *, NSNumber *> *weights = [NSMutableDictionary dictionaryWithObject:@1.0f forKey:w];
        if ([g_sem_words containsString:w]) {
            for (NSString *nb in [g_sem_words neighborsForString:w maximumCount:SEM_NEIGHBORS distanceType:NLDistanceTypeCosine]) {
                double sim = 1.0 - [g_sem_words distanceBetweenString:w andString:nb distanceType:NLDistanceTypeCosine];
                if (sim > SEM_NEIGHBOR_MIN && !weights[nb.lowercaseString]) weights[nb.lowercaseString] = @((float)sim * SEM_NEIGHBOR_SCALE);
            }
        }
        vDSP_vclr(g_sem_wbest, 1, g_sem_n);
        [weights enumerateKeysAndObjectsUsingBlock:^(NSString *tok, NSNumber *wt, BOOL *stop) {
            (void)stop;
            float v = wt.floatValue;
            [g_sem_tokens[tok] enumerateIndexesUsingBlock:^(NSUInteger r, BOOL *stop2) {
                (void)stop2;
                if (v > g_sem_wbest[r]) g_sem_wbest[r] = v;
            }];
        }];
        vDSP_vadd(g_sem_lex, 1, g_sem_wbest, 1, g_sem_lex, 1, g_sem_n);
    }
}

static NSData *sem_rank(NSString *q) {
    NSArray<NSString *> *content = sem_content_words(q);
    if (!content || ![g_sem_emb getVector:g_sem_q forString:q] || !sem_normalize(g_sem_q, g_sem_dim)) return [NSData data];
    vDSP_mmul(g_sem_mat, 1, g_sem_q, 1, g_sem_score, 1, g_sem_n, 1, g_sem_dim);
    sem_lexical_boost(content);
    float lam = SEM_LEX_WEIGHT / sqrtf((float)content.count);
    vDSP_vsma(g_sem_lex, 1, &lam, g_sem_score, 1, g_sem_score, 1, g_sem_n);
    float mean = 0.0f, sd = 0.0f;
    vDSP_normalize(g_sem_score, 1, NULL, 1, &mean, &sd, g_sem_n);
    if (!(sd > 1e-6f)) return [NSData data];
    float strong = mean + SEM_Z_STRONG * sd, lexical = mean + SEM_Z_LEXICAL * sd;
    NSUInteger top[SEM_MAX_HITS];
    float top_s[SEM_MAX_HITS];
    NSUInteger k = 0;
    for (NSUInteger r = 0; r < g_sem_n; r++) {
        float s = g_sem_score[r];
        if (!(s >= strong || (g_sem_lex[r] > 0.0f && s >= lexical))) continue;
        if (k == SEM_MAX_HITS && s <= top_s[k - 1]) continue;
        NSUInteger p = k < SEM_MAX_HITS ? k++ : k - 1;
        while (p > 0 && top_s[p - 1] < s) { top_s[p] = top_s[p - 1]; top[p] = top[p - 1]; p--; }
        top_s[p] = s;
        top[p] = r;
    }
    NSMutableString *out = [NSMutableString string];
    for (NSUInteger i = 0; i < k; i++) [out appendFormat:i == 0 ? @"%u" : @" %u", g_sem_idx[top[i]]];
    return [out dataUsingEncoding:NSUTF8StringEncoding];
}

uint64_t switchblade_mac_emoji_semantic_query(const uint8_t *query, uint64_t query_len, uint8_t *out, uint64_t out_cap) {
    if (!query || !out || out_cap == 0) return 0uLL;
    if (!atomic_load_explicit(&g_sem_ready, memory_order_acquire)) return 0uLL;
    if (query_len < SEM_MIN_QUERY_BYTES || query_len > SEM_MAX_QUERY_BYTES) return 0uLL;
    bool letter = false;
    for (uint64_t i = 0; i < query_len && !letter; i++) {
        uint8_t c = query[i];
        letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    }
    if (!letter) return 0uLL;
    if (pthread_mutex_trylock(&g_sem_mu) != 0) return 0uLL;
    uint64_t wrote = 0uLL;
    @autoreleasepool {
        NSString *raw = [[NSString alloc] initWithBytes:query length:(NSUInteger)query_len encoding:NSUTF8StringEncoding];
        NSString *q = [[raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]] lowercaseString];
        if (q.length > 0) {
            if (![q isEqualToString:g_sem_last_q]) {
                g_sem_last_out = sem_rank(q);
                g_sem_last_q = q;
            }
            NSData *hit = g_sem_last_out;
            NSUInteger len = hit.length;
            // Never split an index: trim back to the last whole token that fits.
            if (len > out_cap) {
                const uint8_t *b = hit.bytes;
                len = (NSUInteger)out_cap;
                while (len > 0 && b[len] != ' ') len--;
            }
            memcpy(out, hit.bytes, len);
            wrote = (uint64_t)len;
        }
    }
    pthread_mutex_unlock(&g_sem_mu);
    return wrote;
}