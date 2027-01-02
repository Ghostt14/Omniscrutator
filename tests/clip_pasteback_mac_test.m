// Regression test for macOS paste-back snapshot/restore when NSPasteboard.pasteboardItems
// (or item.types / dataForType:) returns nil on a retrieval error vs @[] for an empty board.
// Never reads or writes the real system NSPasteboard.
//
// Compile & run:
//   xcrun clang -std=c23 -fobjc-arc -O2 -Wall -Wextra -Werror \
//     -Ilibs/switchblade_host/mac -Ilibs/ui/mac \
//     -framework Cocoa -framework Carbon -framework ApplicationServices -framework QuartzCore \
//     -Wl,-dead_strip \
//     tests/clip_pasteback_mac_test.m -o /tmp/clip_pasteback_mac_test && /tmp/clip_pasteback_mac_test
#include "desktop_internal.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

@interface FakePBItem : NSObject
@property (nonatomic, strong) NSMutableDictionary<NSPasteboardType, NSData *> *payload;
@property (nonatomic, assign) unsigned failTypesOnRead; // 1-based read index to return nil, 0 = never
@property (nonatomic, assign) unsigned typesReads;
@property (nonatomic, assign) bool failDataRead;
@end

@implementation FakePBItem
- (instancetype)init {
    self = [super init];
    if (self) _payload = [NSMutableDictionary dictionary];
    return self;
}
- (NSArray<NSPasteboardType> *)types {
    self.typesReads++;
    if (self.failTypesOnRead != 0 && self.typesReads == self.failTypesOnRead) return nil;
    return self.payload.allKeys;
}
- (NSData *)dataForType:(NSPasteboardType)type {
    if (self.failDataRead) return nil;
    return self.payload[type];
}
- (BOOL)setData:(NSData *)data forType:(NSPasteboardType)type {
    self.payload[type] = [data copy];
    return YES;
}
@end

@interface FakePasteboard : NSObject
@property (nonatomic, assign) NSInteger cc;
@property (nonatomic, assign) bool failNextItemsRead;
@property (nonatomic, assign) unsigned itemsReads;
@property (nonatomic, assign) unsigned clearCalls;
@property (nonatomic, strong) NSArray *items;
@end

@implementation FakePasteboard
- (instancetype)init {
    self = [super init];
    if (self) {
        _cc = 1;
        _items = @[];
    }
    return self;
}
- (NSInteger)changeCount { return self.cc; }
- (NSArray<NSPasteboardItem *> *)pasteboardItems {
    self.itemsReads++;
    if (self.failNextItemsRead) {
        self.failNextItemsRead = false;
        return nil;
    }
    return (NSArray<NSPasteboardItem *> *)self.items;
}
- (NSArray<NSPasteboardType> *)types {
    NSMutableArray<NSPasteboardType> *out = [NSMutableArray array];
    for (id item in self.items) {
        NSArray<NSPasteboardType> *ts = [item types];
        if (ts) [out addObjectsFromArray:ts];
    }
    return out;
}
- (NSPasteboardType)availableTypeFromArray:(NSArray<NSPasteboardType> *)types {
    NSArray<NSPasteboardType> *cur = [self types];
    for (NSPasteboardType t in types) {
        if ([cur containsObject:t]) return t;
    }
    return nil;
}
- (NSString *)stringForType:(NSPasteboardType)type {
    id first = self.items.firstObject;
    if (!first) return nil;
    NSData *data = [first dataForType:type];
    if (!data) return nil;
    return [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
}
- (NSInteger)clearContents {
    self.clearCalls++;
    self.items = @[];
    return ++self.cc;
}
- (BOOL)setString:(NSString *)str forType:(NSPasteboardType)type {
    if (self.items.count == 0) {
        self.items = @[[[FakePBItem alloc] init]];
    }
    NSData *data = [str dataUsingEncoding:NSUTF8StringEncoding];
    return [self.items.firstObject setData:data forType:type];
}
- (BOOL)writeObjects:(NSArray *)objects {
    NSMutableArray *copied = [NSMutableArray arrayWithCapacity:objects.count];
    for (id obj in objects) {
        if ([obj isKindOfClass:[NSPasteboardItem class]]) {
            NSPasteboardItem *src = (NSPasteboardItem *)obj;
            FakePBItem *dst = [[FakePBItem alloc] init];
            for (NSPasteboardType t in src.types) {
                NSData *d = [src dataForType:t];
                if (d) [dst setData:d forType:t];
            }
            [copied addObject:dst];
        } else {
            [copied addObject:obj];
        }
    }
    self.items = copied;
    return YES;
}
@end

static FakePasteboard *g_fake_pb = nil;

@interface NSPasteboard (ClipPastebackTest)
+ (NSPasteboard *)testGeneralPasteboard;
@end
@implementation NSPasteboard (ClipPastebackTest)
+ (NSPasteboard *)testGeneralPasteboard {
    return (NSPasteboard *)g_fake_pb;
}
@end

#define generalPasteboard testGeneralPasteboard
#include "desktop_clip_mac.m"
#include "desktop_mac.m"

static FakePasteboard *fresh_board(NSString *initial_text) {
    FakePasteboard *pb = [[FakePasteboard alloc] init];
    if (initial_text) {
        assert([pb setString:initial_text forType:NSPasteboardTypeString]);
    }
    pb.itemsReads = 0;
    pb.clearCalls = 0;
    g_fake_pb = pb;
    return pb;
}

static bool board_has_type(FakePasteboard *pb, NSPasteboardType type) {
    return [[pb types] containsObject:type];
}

int main(void) {
    @autoreleasepool {
        SwitchbladeDesktop *d = (SwitchbladeDesktop *)calloc(1, sizeof(SwitchbladeDesktop));
        assert(d != NULL);
        d->host = 11u;
        atomic_store(&g_desktop, d);

        // 0. Genuinely empty pasteboard (@[]) restores back to empty.
        {
            FakePasteboard *pb = fresh_board(nil);
            NSInteger cc = -1;
            bool ok = desktop_paste_tx_write(d, true, &cc, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"a\nb" forType:NSPasteboardTypeString];
            });
            assert(ok && cc == pb.changeCount);
            assert(pb.itemsReads == 1);
            assert(board_has_type(pb, @"org.nspasteboard.TransientType"));
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc);
            assert(pb.clearCalls - clears_before == 1);
            assert(pb.items.count == 0);
            assert([pb stringForType:NSPasteboardTypeString] == nil);
            assert(d->pb_last_change_count == pb.changeCount);
        }

        // 1. Readable pasteboard restores previous text and reads pasteboardItems only once.
        {
            FakePasteboard *pb = fresh_board(@"old");
            NSInteger cc = -1;
            bool ok = desktop_paste_tx_write(d, true, &cc, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"a\nb" forType:NSPasteboardTypeString];
            });
            assert(ok && cc == pb.changeCount);
            assert(pb.itemsReads == 1);
            assert(board_has_type(pb, @"org.nspasteboard.TransientType"));
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc);
            assert(pb.clearCalls - clears_before == 1);
            assert([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"old"]);
            assert(d->pb_last_change_count == pb.changeCount);
        }

        // 2. nil pasteboardItems (read error) latches skip_restore and must not clear on restore.
        {
            FakePasteboard *pb = fresh_board(@"old");
            pb.failNextItemsRead = true;
            NSInteger cc = -1;
            bool ok = desktop_paste_tx_write(d, true, &cc, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"a\nb" forType:NSPasteboardTypeString];
            });
            assert(ok && cc == pb.changeCount);
            assert(pb.itemsReads == 1);
            assert(!board_has_type(pb, @"org.nspasteboard.TransientType"));
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc);
            assert(pb.clearCalls - clears_before == 0);
            assert([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"a\nb"]);
        }

        // 3. nil pasteboardItems followed by a newer external copy preserves the newer copy.
        {
            FakePasteboard *pb = fresh_board(@"old");
            pb.failNextItemsRead = true;
            NSInteger cc = -1;
            bool ok = desktop_paste_tx_write(d, true, &cc, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"a\nb" forType:NSPasteboardTypeString];
            });
            assert(ok);
            [pb clearContents];
            assert([pb setString:@"new" forType:NSPasteboardTypeString]);
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc);
            assert(pb.clearCalls - clears_before == 0);
            assert([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"new"]);
        }

        // 4. nil item.types (first or second read) latches skip_restore and does not clear.
        for (unsigned fail_read = 1; fail_read <= 2; fail_read++) {
            FakePasteboard *pb = fresh_board(@"old");
            FakePBItem *item = (FakePBItem *)pb.items.firstObject;
            item.failTypesOnRead = fail_read;
            NSInteger cc = -1;
            bool ok = desktop_paste_tx_write(d, true, &cc, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"a\nb" forType:NSPasteboardTypeString];
            });
            assert(ok);
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc);
            assert(pb.clearCalls - clears_before == 0);
            assert([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"a\nb"]);
        }

        // 5. nil dataForType: latches skip_restore and does not clear.
        {
            FakePasteboard *pb = fresh_board(@"old");
            FakePBItem *item = (FakePBItem *)pb.items.firstObject;
            item.failDataRead = true;
            NSInteger cc = -1;
            bool ok = desktop_paste_tx_write(d, true, &cc, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"a\nb" forType:NSPasteboardTypeString];
            });
            assert(ok);
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc);
            assert(pb.clearCalls - clears_before == 0);
            assert([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"a\nb"]);
        }

        // 6. nil pasteboardItems + failed write with restore_on_fail=true must not wipe "old".
        {
            FakePasteboard *pb = fresh_board(@"old");
            pb.failNextItemsRead = true;
            NSInteger cc = -1;
            bool ok = desktop_paste_tx_write(d, true, &cc, ^bool(NSPasteboard *b) {
                (void)b;
                return false;
            });
            assert(!ok && cc == pb.changeCount);
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc);
            assert(pb.clearCalls - clears_before == 0);
            assert([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"old"]);
        }

        // 7. A failed nested write (restore_on_fail=false) reusing a skip_restore snapshot must
        //    not clear the earlier transaction's skip_restore latch.
        {
            FakePasteboard *pb = fresh_board(@"old");
            pb.failNextItemsRead = true;
            NSInteger cc1 = -1;
            bool ok1 = desktop_paste_tx_write(d, true, &cc1, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"first\nline" forType:NSPasteboardTypeString];
            });
            assert(ok1);
            NSInteger cc2 = -1;
            bool ok2 = desktop_paste_tx_write(d, false, &cc2, ^bool(NSPasteboard *b) {
                (void)b;
                return false;
            });
            assert(!ok2 && cc2 == -1);
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc1);
            assert(pb.clearCalls - clears_before == 0);
            assert([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"first\nline"]);
        }

        // 8. A second succeeding write reusing a skip_restore snapshot keeps skip_restore latched.
        {
            FakePasteboard *pb = fresh_board(@"old");
            pb.failNextItemsRead = true;
            NSInteger cc1 = -1;
            assert(desktop_paste_tx_write(d, true, &cc1, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"first\nline" forType:NSPasteboardTypeString];
            }));
            NSInteger cc2 = -1;
            assert(desktop_paste_tx_write(d, true, &cc2, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"second\nline" forType:NSPasteboardTypeString];
            }));
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc1);
            pasteboard_restore_if_unchanged(d, cc2);
            assert(pb.clearCalls - clears_before == 0);
            assert([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"second\nline"]);
        }

        // 9. Secret paste-back after nil pasteboardItems keeps all concealed/transient markers
        //    and does not clear on restore.
        {
            FakePasteboard *pb = fresh_board(@"old");
            pb.failNextItemsRead = true;
            NSInteger cc = -1;
            bool ok = desktop_paste_tx_write(d, true, &cc, ^bool(NSPasteboard *b) {
                return desktop_write_secret_pb(b, @"secret-token");
            });
            assert(ok);
            assert(board_has_type(pb, @"org.nspasteboard.ConcealedType"));
            assert(board_has_type(pb, @"org.nspasteboard.TransientType"));
            assert(board_has_type(pb, @"org.nspasteboard.AutoGeneratedType"));
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc);
            assert(pb.clearCalls - clears_before == 0);
            assert(board_has_type(pb, @"org.nspasteboard.ConcealedType"));
            assert([[pb stringForType:NSPasteboardTypeString] isEqualToString:@"secret-token"]);
        }

        // 10. pasteboard_has_lazy_promises fails closed on nil items or nil item.types.
        {
            FakePasteboard *pb = fresh_board(nil);
            assert(!pasteboard_has_lazy_promises((NSPasteboard *)pb));
            pb.failNextItemsRead = true;
            assert(pasteboard_has_lazy_promises((NSPasteboard *)pb));

            pb = fresh_board(@"plain");
            assert(!pasteboard_has_lazy_promises((NSPasteboard *)pb));
            ((FakePBItem *)pb.items.firstObject).failTypesOnRead = 2;
            assert(pasteboard_has_lazy_promises((NSPasteboard *)pb));

            pb = fresh_board(nil);
            assert([pb setString:@"" forType:@"com.apple.pasteboard.promised-file-url"]);
            assert(pasteboard_has_lazy_promises((NSPasteboard *)pb));
        }

        // 11. Subsequent genuinely empty pasteboard resets skip_restore and clears back to empty.
        {
            FakePasteboard *pb = fresh_board(nil);
            NSInteger cc = -1;
            assert(desktop_paste_tx_write(d, true, &cc, ^bool(NSPasteboard *b) {
                [b clearContents];
                return [b setString:@"a\nb" forType:NSPasteboardTypeString];
            }));
            unsigned clears_before = pb.clearCalls;
            pasteboard_restore_if_unchanged(d, cc);
            assert(pb.clearCalls - clears_before == 1);
            assert(pb.items.count == 0);
        }

        atomic_store(&g_desktop, NULL);
        free(d);
        printf("clip_pasteback_mac_test: ok\n");
    }
    return 0;
}
