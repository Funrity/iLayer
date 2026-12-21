// Objective-C self-test (manual reference counting) for the iLayer runtime.
// Declares NSObject itself: there is no SDK, the runtime provides the class.
typedef signed char BOOL;
extern int puts(const char*);

@interface NSObject {
    Class isa;
}
+ (id)alloc;
+ (Class)class;
- (id)init;
- (void)dealloc;
- (Class)class;
- (BOOL)isKindOfClass:(Class)c;
- (BOOL)respondsToSelector:(SEL)s;
- (id)retain;
- (void)release;
- (unsigned long)retainCount;
@end

@interface Animal : NSObject {
@public
    int legs;
    int tag;
}
- (id)initWithLegs:(int)n;
- (int)legs;
- (int)speak;
- (int)greet;
+ (int)kingdomCount;
@end

@implementation Animal
- (id)initWithLegs:(int)n {
    self = [super init];
    if (self) {
        legs = n;
        tag = 1;
    }
    return self;
}
- (int)legs { return legs; }
- (int)speak { return 100; }
- (int)greet { return [self speak] + 1; }
+ (int)kingdomCount { return 1; }
@end

@interface Dog : Animal {
@public
    double weight;
}
- (int)speak;
- (double)scaled:(double)f;
@end

@implementation Dog
- (int)speak { return [super speak] + 7; }
- (double)scaled:(double)f { return weight * f; }
+ (int)kingdomCount { return [super kingdomCount] + 10; }
@end

@interface Dog (Tricks)
- (int)trick;
@end

@implementation Dog (Tricks)
- (int)trick { return 5; }
@end

static int gDeallocs;
static int gLoads;
static int gInits;

@interface Tracker : NSObject
@end

@implementation Tracker
+ (void)load { gLoads++; }
+ (void)initialize { gInits++; }
- (void)dealloc {
    gDeallocs++;
    [super dealloc];
}
@end

int main(void) {
    if (gLoads != 1) return 20;                           // +load ran before main
    if (gInits != 0) return 21;                           // +initialize is lazy
    Dog* d = [[Dog alloc] initWithLegs:4];                // alloc, init, super init
    d->weight = 2.5;
    if ([d legs] != 4) return 1;
    if ([d speak] != 107) return 2;                       // [super speak]
    if ([d greet] != 108) return 3;                       // overridden method via inherited one
    if ([Dog kingdomCount] != 11) return 4;               // class method + super in class method
    if ([d scaled:2.0] != 5.0) return 5;                  // floating point through objc_msgSend
    if ([d trick] != 5) return 6;                         // category method
    if (![d isKindOfClass:[Animal class]]) return 7;
    if ([d isKindOfClass:[Tracker class]]) return 8;
    if (gInits != 1) return 22;                           // +initialize ran when Tracker was first messaged
    if (![d respondsToSelector:@selector(trick)]) return 9;
    if ([d respondsToSelector:@selector(nope)]) return 10;
    Tracker* t = [[Tracker alloc] init];
    [t retain];
    if ([t retainCount] != 2) return 11;
    [t release];
    [t release];                                          // reaches zero: -dealloc runs
    if (gDeallocs != 1) return 12;
    id nothing = 0;
    if ([nothing legs] != 0) return 13;                   // messaging nil
    [d release];
    puts("objc mrc ok");
    return 42;
}
