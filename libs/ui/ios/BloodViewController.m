#import "BloodViewController.h"
#import "BloodApp.h"
#import "../mac/ui_abi.h"
#import <QuartzCore/CAMetalLayer.h>

// HostEvent on the wire: points in sixteenths, time in monotonic ns.
enum { Tick = 1, Resize, Move, Down, Up, Scroll, Key };
enum { WantsFrame = 1, WantsKeyboard = 2, Snapshot = 4 };

@interface BloodSurface : UIView <UITextFieldDelegate>
@property(nonatomic) uint64_t handle;
@property(nonatomic) UiMetal *renderer;
@property(nonatomic) NSURL *snapshotURL;
@property(nonatomic) CADisplayLink *link;
@property(nonatomic) UITextField *input;
@property(nonatomic) NSUInteger editorBytes;
@property(nonatomic) NSDictionary<NSNumber *, UIAccessibilityElement *> *elements;
@property(nonatomic, weak) UITouch *finger;
@property(nonatomic) CGPoint origin, previous;
@property(nonatomic) BOOL dragging, suspended, retry;
@property(nonatomic) CGSize size;
@property(nonatomic) CGFloat scale;
- (void)send:(uint32_t)kind mods:(uint32_t)mods a:(int32_t)a b:(int32_t)b text:(NSData *)text;
@end

@interface BloodElement : UIAccessibilityElement
@property(nonatomic) uint64_t node;
@end

@implementation BloodElement
- (BOOL)accessibilityActivate {
    if (!(self.accessibilityTraits & UIAccessibilityTraitButton) ||
        (self.accessibilityTraits & UIAccessibilityTraitNotEnabled)) return NO;
    BloodSurface *surface = self.accessibilityContainer;
    if (surface.elements[@(_node)] != self) return NO;
    [surface send:UI_EV_A11Y_ACTION mods:UI_A11Y_ACT_PRESS a:(int32_t)_node b:(int32_t)(_node >> 32) text:nil];
    return YES;
}
@end

// A synchronous borrow only. Never interpret a Blood integer as a native pointer.
static __weak BloodSurface *current;
static BloodSurface *surface(uint64_t h) {
    BloodSurface *s = NSThread.isMainThread ? current : nil;
    return h && h == s.handle ? s : nil;
}

float blood_ui_measure_text(uint64_t h, const uint8_t *p, uint64_t n, float pt, uint64_t weight,
                            const uint8_t *family, uint64_t len) {
    return ui_metal_measure_text(surface(h).renderer, p, n, pt, (uint32_t)weight, family, len);
}

uint64_t blood_ui_font_metrics(uint64_t h, float size_pt, uint64_t face, float *out, uint64_t out_cap) {
    BloodSurface *s = surface(h);
    if (!s || !s.renderer || !out || out_cap < 4u || face > UINT32_MAX) return 0;
    float m[4] = { 0 };
    if (!ui_metal_font_metrics(s.renderer, size_pt, (uint32_t)face, m)) return 0;
    memcpy(out, m, sizeof m);
    return 4;
}

uint64_t blood_ui_toggle_fullscreen(uint64_t h) { (void)h; return 0; }

uint64_t blood_ui_present_frame(uint64_t h, const QuadInst *q, uint64_t nq, const TriInst *tri, uint64_t nt,
    const IconRun *icons, uint64_t ni, const TextRun *runs, uint64_t nr, const uint8_t *bytes, uint64_t nb,
    const StrokeInst *lines, uint64_t nl, const ImageInst *images, uint64_t nm, const ClipRect *clips, uint64_t nc,
    uint64_t flags, uint64_t sidebar) {
    BloodSurface *s = surface(h);
    // Accept known PresentArgs.flags bits: active (0x1), frame kind (0x6), offscreen (0x8), sync tx (0x10).
    const uint64_t known_flags = 1uLL | 6uLL | (uint64_t)UI_PRESENT_OFFSCREEN | (uint64_t)UI_PRESENT_SYNC_TX;
    if (!s || (flags & ~known_flags) != 0uLL || sidebar || (nq | nt | ni | nr | nl | nc) > UINT32_MAX) return 0;
    bool offscreen = (flags & UI_PRESENT_OFFSCREEN) != 0uLL;
    bool sync_tx = ((flags & UI_PRESENT_SYNC_TX) != 0uLL) && [NSThread isMainThread];
    if (nm) NSLog(@"Blood iOS: image uploads unavailable");
    // Extend a solid root behind the safe area, using the same linear sRGB as Metal.
    if (!offscreen && nq && q[0].fill[3] == 1 && q[0].rect[2] >= s.size.width && q[0].rect[3] >= s.size.height) {
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceLinearSRGB);
        CGFloat rgba[] = {q[0].fill[0], q[0].fill[1], q[0].fill[2], 1};
        CGColorRef color = CGColorCreate(space, rgba);
        s.superview.backgroundColor = [UIColor colorWithCGColor:color];
        CGColorRelease(color);
        CGColorSpaceRelease(space);
    }
    uint64_t dropped = ui_metal_dropped_frames(s.renderer);
    uint64_t us = ui_metal_render_frame(s.renderer, q, (uint32_t)nq, tri, (uint32_t)nt, icons, (uint32_t)ni,
        runs, (uint32_t)nr, bytes, nb, lines, (uint32_t)nl, images, (uint32_t)nm, clips, (uint32_t)nc, sync_tx, 0, offscreen);
    s.retry = ui_metal_dropped_frames(s.renderer) != dropped;
    return us;
}

static NSString *span(const uint8_t *p, uint64_t n, uint32_t start, uint32_t size) {
    if (!size || start > n || size > n - start) return nil;
    return [[NSString alloc] initWithBytes:p + start length:size encoding:NSUTF8StringEncoding];
}

uint64_t blood_ui_a11y_update(uint64_t h, const UiA11yNode *nodes, uint64_t count,
    const uint64_t *removed, uint64_t removedCount, const uint8_t *p, uint64_t n, uint64_t focus, uint64_t hasFocus) {
    (void)removed; (void)focus; (void)hasFocus;
    BloodSurface *s = surface(h);
    if (!s || removedCount) return 0;
    NSMutableArray *ordered = [NSMutableArray arrayWithCapacity:count];
    NSMutableDictionary *next = [NSMutableDictionary dictionaryWithCapacity:count];
    for (uint64_t i = 0; i < count; i++) {
        const UiA11yNode *node = &nodes[i];
        NSNumber *key = @(node->id);
        BloodElement *e = (BloodElement *)s.elements[key] ?: [[BloodElement alloc] initWithAccessibilityContainer:s];
        e.node = node->id;
        e.accessibilityLabel = span(p, n, node->label_at, node->label_len);
        e.accessibilityValue = span(p, n, node->value_at, node->value_len);
        UIAccessibilityTraits traits = node->role == UI_A11Y_ROLE_BUTTON ? UIAccessibilityTraitButton : UIAccessibilityTraitStaticText;
        if (node->flags & UI_A11Y_FLAG_DISABLED) traits |= UIAccessibilityTraitNotEnabled;
        if (node->flags & (UI_A11Y_FLAG_SELECTED | UI_A11Y_FLAG_CHECKED)) traits |= UIAccessibilityTraitSelected;
        e.accessibilityTraits = traits;
        e.accessibilityFrameInContainerSpace = CGRectMake(node->x, node->y, node->w, node->h);
        next[key] = e;
        [ordered addObject:e];
    }
    s.elements = next;
    s.accessibilityElements = ordered;
    return 1;
}

static int32_t fixed(CGFloat x) { return (int32_t)lrint(x * 16); }

@implementation BloodSurface
+ (Class)layerClass { return CAMetalLayer.class; }
- (BOOL)canBecomeFirstResponder { return YES; }

- (instancetype)initWithFrame:(CGRect)frame {
    if (!(self = [super initWithFrame:frame])) return nil;
    // Only the system input session lives here. Blood paints the entire field.
    _input = [[UITextField alloc] initWithFrame:CGRectZero];
    _input.autocorrectionType = UITextAutocorrectionTypeNo;
    _input.isAccessibilityElement = NO;
    _input.autocapitalizationType = UITextAutocapitalizationTypeSentences;
    _input.returnKeyType = UIReturnKeyDone;
    _input.delegate = self;
    [self addSubview:_input];
    [self addGestureRecognizer:[[UIHoverGestureRecognizer alloc] initWithTarget:self action:@selector(hover:)]];
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    [nc addObserver:self selector:@selector(edited:) name:UITextFieldTextDidChangeNotification object:_input];
    [nc addObserver:self selector:@selector(suspend:) name:UIApplicationWillResignActiveNotification object:nil];
    [nc addObserver:self selector:@selector(resume:) name:UIApplicationDidBecomeActiveNotification object:nil];
    return self;
}

- (void)didMoveToWindow {
    [super didMoveToWindow];
    [_link invalidate];
    _link = nil;
    if (!self.window) { [self suspend:nil]; return; }
    _link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
    _link.paused = YES;
    [_link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    [self resume:nil];
}

- (void)dealloc {
    if (_handle) blood_ios_close(_handle);
    if (_renderer) ui_metal_destroy(_renderer);
}

- (void)suspend:(NSNotification *)notification {
    (void)notification;
    _finger = nil;
    _suspended = YES;
    _link.paused = YES;
}

- (void)resume:(NSNotification *)notification {
    (void)notification;
    _suspended = NO;
    _size = CGSizeZero;
    [self setNeedsLayout];
}

- (void)layoutSubviews {
    [super layoutSubviews];
    CGSize size = CGSizeMake(floor(self.bounds.size.width), floor(self.bounds.size.height));
    CGFloat scale = self.window.screen.scale;
    if (_suspended || !self.window || size.width < 1 || size.height < 1 || scale <= 0) return;
    if (CGSizeEqualToSize(_size, size) && _scale == scale) return;
    _size = size;
    _scale = scale;
    _finger = nil;
    if (!_handle) {
        NSData *data = [NSData dataWithContentsOfURL:_snapshotURL];
        _handle = blood_ios_open(data.bytes, data.length);
        if (!_handle) { NSLog(@"Cannot open Blood snapshot: %s", blood_last_trap_msg()); return; }
    }
    if (!_renderer) {
        _renderer = ui_metal_create((__bridge void *)self.layer, size.width, size.height, scale, false);
        if (!_renderer) { NSLog(@"Cannot initialize Metal"); return; }
    } else {
        ui_metal_resize(_renderer, size.width, size.height, scale);
    }
    [self send:Resize mods:0 a:fixed(size.width) b:fixed(size.height) text:nil];
}

- (void)tick:(CADisplayLink *)link {
    (void)link;
    [self send:_retry ? Resize : Tick mods:0 a:fixed(_size.width) b:fixed(_size.height) text:nil];
}

- (void)send:(uint32_t)kind mods:(uint32_t)mods a:(int32_t)a b:(int32_t)b text:(NSData *)text {
    if (_suspended || !_renderer || !_handle || current) return;
    current = self;
    uint32_t requests = blood_ios_event(_handle, kind, mods, a, b, (uint64_t)(CACurrentMediaTime() * 1e9),
                                        UIAccessibilityIsReduceMotionEnabled(), text.bytes, text.length);
    current = nil;
    if (blood_last_trap_code()) { NSLog(@"Blood frame failed: %s", blood_last_trap_msg()); _link.paused = YES; return; }
    _link.paused = !_retry && !(requests & WantsFrame);
    if (requests & Snapshot) {
        NSMutableData *data = [NSMutableData dataWithLength:8192];
        uint64_t n = blood_ios_snapshot(_handle, data.mutableBytes, data.length);
        if (n > data.length) {
            data.length = n;
            n = blood_ios_snapshot(_handle, data.mutableBytes, data.length);
        }
        NSError *error = nil;
        if (n && n <= data.length) data.length = n;
        if (!n || n > data.length || ![data writeToURL:_snapshotURL options:NSDataWritingAtomic error:&error])
            NSLog(@"Cannot save Blood snapshot: %@", error);
    }
    _editorBytes = requests >> 8;
    if (requests & WantsKeyboard) {
        if (!_input.isFirstResponder) [_input becomeFirstResponder];
    } else if (_input.isFirstResponder || _input.hasText) {
        if (_input.isFirstResponder) [_input resignFirstResponder];
        _input.text = @"";
    }
}

- (void)point:(uint32_t)kind at:(CGPoint)p {
    [self send:kind mods:0 a:fixed(p.x) b:fixed(p.y) text:nil];
}
- (void)hover:(UIHoverGestureRecognizer *)recognizer {
    if (!_finger) [self point:Move at:recognizer.state == UIGestureRecognizerStateEnded ? CGPointMake(-1, -1) : [recognizer locationInView:self]];
}
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    (void)event;
    _finger = touches.anyObject;
    _origin = _previous = [_finger locationInView:self];
    _dragging = NO;
    [self point:Down at:_origin];
}
- (void)track:(UITouch *)touch {
    CGPoint p = [touch locationInView:self];
    if (!_dragging && hypot(p.x - _origin.x, p.y - _origin.y) > 7) {
        _dragging = YES;
        [self point:UI_EV_BLUR at:_origin];
    }
    if (_dragging) {
        [self send:Scroll mods:0 a:0 b:fixed(_previous.y - p.y) text:nil];
        _previous = p;
    }
}
- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    (void)event;
    if (_finger && [touches containsObject:_finger]) [self track:_finger];
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    (void)event;
    if (!_finger || ![touches containsObject:_finger]) return;
    [self track:_finger];
    if (!_dragging) [self point:Up at:[_finger locationInView:self]];
    _finger = nil;
}
- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    (void)touches; (void)event;
    _finger = nil;
    [self point:UI_EV_BLUR at:_origin];
}
- (BOOL)accessibilityScroll:(UIAccessibilityScrollDirection)direction {
    if (direction != UIAccessibilityScrollDirectionDown && direction != UIAccessibilityScrollDirectionUp) return NO;
    [self point:Move at:CGPointMake(_size.width / 2, _size.height / 2)];
    CGFloat delta = _size.height / 3 * (direction == UIAccessibilityScrollDirectionDown ? 1 : -1);
    [self send:Scroll mods:0 a:0 b:fixed(delta) text:nil];
    UIAccessibilityPostNotification(UIAccessibilityPageScrolledNotification, nil);
    return YES;
}
- (void)edited:(NSNotification *)notification {
    (void)notification;
    NSData *text = [_input.text dataUsingEncoding:NSUTF8StringEncoding];
    [self send:_input.markedTextRange ? UI_EV_PREEDIT : UI_EV_COMMIT mods:0 a:0 b:0 text:text];
}
- (BOOL)textField:(UITextField *)field shouldChangeCharactersInRange:(NSRange)range replacementString:(NSString *)replacement {
    NSString *value = [field.text stringByReplacingCharactersInRange:range withString:replacement];
    return [value lengthOfBytesUsingEncoding:NSUTF8StringEncoding] <= _editorBytes &&
           [value rangeOfCharacterFromSet:NSCharacterSet.newlineCharacterSet].location == NSNotFound;
}
- (BOOL)textFieldShouldReturn:(UITextField *)field {
    if (!field.markedTextRange) [self send:Key mods:0 a:UI_KEY_ENTER b:0 text:nil];
    return NO;
}
- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    UIKey *key = presses.anyObject.key;
    if (key && (key.keyCode == UIKeyboardHIDUsageKeyboardEscape || key.keyCode == UIKeyboardHIDUsageKeyboardTab ||
                key.keyCode == UIKeyboardHIDUsageKeyboardReturnOrEnter)) {
        int code = key.keyCode == UIKeyboardHIDUsageKeyboardEscape ? UI_KEY_ESCAPE :
            key.keyCode == UIKeyboardHIDUsageKeyboardTab ? UI_KEY_TAB : UI_KEY_ENTER;
        [self send:Key mods:key.modifierFlags & UIKeyModifierShift ? 2 : 0 a:code b:0 text:nil];
    } else [super pressesBegan:presses withEvent:event];
}
@end

@implementation BloodViewController {
    NSURL *_url;
}
- (instancetype)initWithSnapshotURL:(NSURL *)url {
    if ((self = [super initWithNibName:nil bundle:nil])) _url = url;
    return self;
}
- (void)viewDidLoad {
    [super viewDidLoad];
    BloodSurface *surface = [[BloodSurface alloc] initWithFrame:CGRectZero];
    surface.snapshotURL = _url;
    surface.translatesAutoresizingMaskIntoConstraints = NO;
    [self.view addSubview:surface];
    UILayoutGuide *safe = self.view.safeAreaLayoutGuide;
    [NSLayoutConstraint activateConstraints:@[
        [surface.topAnchor constraintEqualToAnchor:safe.topAnchor],
        [surface.leadingAnchor constraintEqualToAnchor:safe.leadingAnchor],
        [surface.trailingAnchor constraintEqualToAnchor:safe.trailingAnchor],
        [surface.bottomAnchor constraintEqualToAnchor:self.view.keyboardLayoutGuide.topAnchor]
    ]];
}
@end
