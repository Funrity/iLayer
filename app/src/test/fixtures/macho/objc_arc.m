// Objective-C self-test with ARC: exercises the objc_retain / release /
// autorelease / storeStrong family and autorelease pools.
typedef signed char BOOL;
#define nil ((id)0)
extern int puts(const char*);

@interface NSObject {
    Class isa;
}
+ (id)alloc;
+ (id)new;
- (id)init;
@end

static int gDeallocs;

@interface Node : NSObject {
@public
    Node* next;
    int value;
}
@property(nonatomic, strong) Node* child;
@property(nonatomic) int value2;
- (id)initWithValue:(int)v;
+ (Node*)nodeWithValue:(int)v;
- (int)sum;
@end

@implementation Node
- (id)initWithValue:(int)v {
    self = [super init];
    if (self) value = v;
    return self;
}
+ (Node*)nodeWithValue:(int)v { return [[Node alloc] initWithValue:v]; }
- (int)sum { return value + (next ? [next sum] : 0); }
- (void)dealloc { gDeallocs++; }
@end

static Node* makeChain(int n) {
    Node* head = nil;
    for (int i = n; i >= 1; --i) {
        Node* nd = [Node nodeWithValue:i];
        nd->next = head;                                   // strong ivar store: objc_storeStrong / retain
        head = nd;
    }
    return head;
}

int main(void) {
    int sum = 0;
    @autoreleasepool {
        Node* chain = makeChain(4);                        // 1+2+3+4
        sum = [chain sum];
        chain.child = [Node nodeWithValue:100];            // synthesized strong setter
        if (chain.child == nil) return 2;
        chain.value2 = 9;                                  // plain property
        if (chain.value2 != 9) return 3;
    }
    if (sum != 10) return 1;
    if (gDeallocs != 5) return 4;                          // 4 chain nodes + child, all released by ARC
    Node* solo = [Node new];
    solo->value = 7;
    if ([solo sum] != 7) return 5;
    puts("objc arc ok");
    return 42;
}
