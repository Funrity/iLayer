// UIKit self-test app: AppDelegate + view controller + custom view subclass with ivars.
// The interfaces below are declared by hand, deliberately with instance variables that
// make the compiled superclass sizes differ from the native UIKit (ivar sliding).
typedef signed char BOOL;
typedef unsigned long NSUInteger;
typedef long NSInteger;
typedef double CGFloat;
#define nil ((id)0)
#define YES ((BOOL)1)
#define NO ((BOOL)0)
extern int puts(const char*);

typedef struct { CGFloat x, y; } CGPoint;
typedef struct { CGFloat width, height; } CGSize;
typedef struct { CGPoint origin; CGSize size; } CGRect;
static inline CGRect CGRectMake(CGFloat x, CGFloat y, CGFloat w, CGFloat h) {
    CGRect r = {{x, y}, {w, h}};
    return r;
}

@protocol NSObject
@end

@interface NSObject <NSObject> {
    Class isa;
}
+ (id)alloc;
- (id)init;
- (id)self;
@end

@interface NSString : NSObject
+ (id)stringWithFormat:(NSString*)fmt, ...;
@end

@interface UIResponder : NSObject
@end
@interface UIColor : NSObject
+ (UIColor*)whiteColor;
+ (UIColor*)colorWithRed:(CGFloat)r green:(CGFloat)g blue:(CGFloat)b alpha:(CGFloat)a;
@end
@interface UIFont : NSObject
+ (UIFont*)boldSystemFontOfSize:(CGFloat)s;
@end
@interface UIView : UIResponder {
    id _compiledA;  // not the real layout
    id _compiledB;
}
- (id)initWithFrame:(CGRect)f;
- (CGRect)bounds;
- (void)setFrame:(CGRect)f;
- (void)setBackgroundColor:(UIColor*)c;
- (void)addSubview:(UIView*)v;
- (void)layoutSubviews;
@end
@interface UILabel : UIView
- (void)setText:(NSString*)t;
- (void)setFont:(UIFont*)f;
- (void)setTextColor:(UIColor*)c;
- (void)setTextAlignment:(NSInteger)a;
@end
@interface UIControl : UIView
- (void)addTarget:(id)t action:(SEL)a forControlEvents:(NSUInteger)e;
@end
@interface UIButton : UIControl
+ (id)buttonWithType:(NSInteger)t;
- (void)setTitle:(NSString*)t forState:(NSUInteger)s;
@end
@interface UIViewController : UIResponder {
    id _compiledV;
}
- (UIView*)view;
- (void)viewDidLoad;
@end
@interface UIWindow : UIView
- (void)setRootViewController:(UIViewController*)vc;
- (void)makeKeyAndVisible;
@end
@interface UIApplication : UIResponder
@end
extern int UIApplicationMain(int argc, char** argv, NSString* principal, NSString* delegate);

// A view with its own instance variables: they must not overlap native UIView storage.
@interface Badge : UIView {
    UILabel* _title;
    int _layouts;
    double _scale;
}
- (id)initWithFrame:(CGRect)f;
- (int)layouts;
@end
@implementation Badge
- (id)initWithFrame:(CGRect)f {
    self = [super initWithFrame:f];
    _scale = 2.0;
    _title = [[UILabel alloc] initWithFrame:CGRectMake(0, 0, 10, 10)];
    [_title setText:@"Badge"];
    [_title setTextColor:[UIColor whiteColor]];
    [_title setTextAlignment:1];
    [self addSubview:_title];
    return self;
}
- (void)layoutSubviews {
    _layouts += 1;
    CGRect b = [self bounds];
    [_title setFrame:CGRectMake(0, 0, b.size.width, b.size.height)];
}
- (int)layouts { return _layouts; }
@end

@interface MainVC : UIViewController {
    UILabel* _label;
    int _count;
    Badge* _badge;
}
- (void)tapped:(id)sender;
@end
@implementation MainVC
- (void)viewDidLoad {
    [super viewDidLoad];
    UIView* v = [self view];
    [v setBackgroundColor:[UIColor colorWithRed:0.9 green:0.95 blue:1.0 alpha:1.0]];
    _label = [[UILabel alloc] initWithFrame:CGRectMake(20, 60, 300, 30)];
    [_label setText:@"Hello from iOS"];
    [_label setFont:[UIFont boldSystemFontOfSize:22]];
    [v addSubview:_label];
    UIButton* b = [UIButton buttonWithType:1];
    [b setFrame:CGRectMake(20, 120, 140, 44)];
    [b setTitle:@"Tap me" forState:0];
    [b addTarget:self action:@selector(tapped:) forControlEvents:64];
    [v addSubview:b];
    _badge = [[Badge alloc] initWithFrame:CGRectMake(20, 200, 120, 40)];
    [_badge setBackgroundColor:[UIColor colorWithRed:0.2 green:0.4 blue:0.8 alpha:1.0]];
    [v addSubview:_badge];
}
- (void)tapped:(id)sender {
    _count += 1;
    [_label setText:[NSString stringWithFormat:@"Count: %d layouts: %d", _count, [_badge layouts] > 0]];
    puts("tapped");
}
@end

@interface AppDelegate : NSObject {
    UIWindow* _window;
}
- (BOOL)application:(UIApplication*)app didFinishLaunchingWithOptions:(id)opts;
@end
@implementation AppDelegate
- (BOOL)application:(UIApplication*)app didFinishLaunchingWithOptions:(id)opts {
    _window = [[UIWindow alloc] initWithFrame:CGRectMake(0, 0, 390, 844)];
    [_window setRootViewController:[[MainVC alloc] init]];
    [_window makeKeyAndVisible];
    puts("uikit ok");
    return YES;
}
@end

int main(int argc, char** argv) {
    return UIApplicationMain(argc, argv, nil, @"AppDelegate");
}
