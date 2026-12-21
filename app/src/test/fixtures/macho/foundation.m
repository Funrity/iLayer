// Foundation self-test (ARC): string / number / array / dictionary literals, formatting,
// fast enumeration, mutable collections, blocks (including __block and captured objects).
typedef signed char BOOL;
typedef unsigned long NSUInteger;
typedef long NSInteger;
#define nil ((id)0)
#define YES ((BOOL)1)
#define NO ((BOOL)0)
extern int puts(const char*);
extern int printf(const char*, ...);
extern void NSLog(id fmt, ...);

typedef struct { NSUInteger location, length; } NSRange;
@class NSArray;

@protocol NSObject
@end
@protocol NSCopying
@end
@protocol NSFastEnumeration
- (NSUInteger)countByEnumeratingWithState:(void*)state objects:(id*)buffer count:(NSUInteger)len;
@end

@interface NSObject <NSObject> {
    Class isa;
}
+ (id)alloc;
+ (id)new;
+ (Class)class;
- (id)init;
- (BOOL)isKindOfClass:(Class)c;
- (BOOL)isEqual:(id)o;
- (id)description;
@end

@interface NSString : NSObject <NSCopying>
- (NSUInteger)length;
- (const char*)UTF8String;
- (BOOL)isEqualToString:(NSString*)s;
- (NSString*)stringByAppendingString:(NSString*)s;
- (NSString*)substringFromIndex:(NSUInteger)i;
- (NSString*)substringToIndex:(NSUInteger)i;
- (BOOL)hasPrefix:(NSString*)s;
- (BOOL)hasSuffix:(NSString*)s;
- (NSRange)rangeOfString:(NSString*)s;
- (unsigned short)characterAtIndex:(NSUInteger)i;
- (int)intValue;
- (double)doubleValue;
- (NSString*)uppercaseString;
- (NSArray*)componentsSeparatedByString:(NSString*)s;
- (NSString*)stringByReplacingOccurrencesOfString:(NSString*)a withString:(NSString*)b;
+ (id)stringWithFormat:(NSString*)fmt, ...;
+ (id)stringWithUTF8String:(const char*)s;
@end
@interface NSMutableString : NSString
- (void)appendString:(NSString*)s;
- (void)appendFormat:(NSString*)fmt, ...;
@end
@interface NSConstantString : NSString
@end

@interface NSNumber : NSObject
+ (NSNumber*)numberWithInt:(int)v;
+ (NSNumber*)numberWithInteger:(NSInteger)v;
+ (NSNumber*)numberWithDouble:(double)v;
+ (NSNumber*)numberWithBool:(BOOL)v;
- (int)intValue;
- (double)doubleValue;
- (BOOL)boolValue;
- (NSInteger)integerValue;
@end

@interface NSArray : NSObject <NSFastEnumeration>
- (NSUInteger)count;
- (id)objectAtIndex:(NSUInteger)i;
- (id)objectAtIndexedSubscript:(NSUInteger)i;
- (id)firstObject;
- (id)lastObject;
- (BOOL)containsObject:(id)o;
- (NSString*)componentsJoinedByString:(NSString*)s;
- (void)enumerateObjectsUsingBlock:(void (^)(id obj, NSUInteger idx, BOOL* stop))block;
+ (id)arrayWithObjects:(const id*)objs count:(NSUInteger)n;
+ (id)arrayWithObjects:(id)first, ...;
@end
@interface NSMutableArray : NSArray
+ (id)array;
- (void)addObject:(id)o;
- (void)removeObjectAtIndex:(NSUInteger)i;
- (void)insertObject:(id)o atIndex:(NSUInteger)i;
@end

@interface NSDictionary : NSObject <NSFastEnumeration>
- (NSUInteger)count;
- (id)objectForKey:(id)k;
- (id)objectForKeyedSubscript:(id)k;
- (NSArray*)allKeys;
+ (id)dictionaryWithObjects:(const id*)objs forKeys:(const id*)keys count:(NSUInteger)n;
+ (id)dictionaryWithObjectsAndKeys:(id)first, ...;
@end
@interface NSMutableDictionary : NSDictionary
+ (id)dictionary;
- (void)setObject:(id)o forKey:(id)k;
- (void)setObject:(id)o forKeyedSubscript:(id)k;
- (void)removeObjectForKey:(id)k;
@end
@interface NSNull : NSObject
+ (NSNull*)null;
@end

// A user-defined class stored in collections (checks retain/release by the containers).
static int gDeallocs;
@interface Item : NSObject {
@public
    int tag;
}
@end
@implementation Item
- (void)dealloc { gDeallocs++; }
@end

static NSString* (^gKeep)(void);

int main(void) {
    int sum = 0;
    @autoreleasepool {
        // 1. strings
        NSString* s = @"hello";
        if ([s length] != 5) return 1;
        if (![s isEqualToString:@"hello"]) return 2;
        NSString* t = [s stringByAppendingString:@", world"];
        if (![t isEqualToString:@"hello, world"]) return 3;
        if (![t hasPrefix:@"hello"] || ![t hasSuffix:@"world"]) return 4;
        NSRange r = [t rangeOfString:@"world"];
        if (r.location != 7 || r.length != 5) return 5;
        if ([t characterAtIndex:1] != 'e') return 6;
        if (![[t substringToIndex:5] isEqualToString:s]) return 7;
        if (![[@"abc" uppercaseString] isEqualToString:@"ABC"]) return 8;
        NSArray* parts = [@"a,b,c" componentsSeparatedByString:@","];
        if ([parts count] != 3 || ![[parts objectAtIndex:2] isEqualToString:@"c"]) return 9;
        if ([@"42" intValue] != 42) return 10;

        // 2. formatting (variadic arguments live on the stack on Darwin)
        NSString* f = [NSString stringWithFormat:@"%d-%s-%@-%.2f-%ld-%c-%x", 7, "x", @"obj", 3.14159, 1234567890123L, 'Z', 255];
        if (![f isEqualToString:@"7-x-obj-3.14-1234567890123-Z-ff"]) { puts(f.UTF8String); return 11; }
        NSMutableString* ms = [NSMutableString new];
        [ms appendString:@"a"];
        [ms appendFormat:@"%d+%d=%d", 1, 2, 3];
        if (![ms isEqualToString:@"a1+2=3"]) return 12;

        // 3. numbers
        NSNumber* n = @42;
        if ([n intValue] != 42 || [@3.5 doubleValue] != 3.5 || ![@YES boolValue] || [@(-7) integerValue] != -7) return 13;

        // 4. arrays
        NSArray* a = @[ @"x", @2, @"z" ];
        if ([a count] != 3 || [a[1] intValue] != 2) return 14;
        if (![a containsObject:@"z"]) return 15;
        if (![[a componentsJoinedByString:@"|"] isEqualToString:@"x|2|z"]) return 16;
        NSArray* v = [NSArray arrayWithObjects:@"p", @"q", nil];
        if ([v count] != 2 || ![[v lastObject] isEqualToString:@"q"]) return 17;
        int seen = 0;
        for (id o in a) { (void)o; seen++; }
        if (seen != 3) return 18;
        NSMutableArray* ma = [NSMutableArray array];
        for (int i = 0; i < 20; i++) {
            Item* it = [Item new];
            it->tag = i;
            [ma addObject:it];
        }
        if ([ma count] != 20) return 19;
        [ma removeObjectAtIndex:0];
        [ma insertObject:@"front" atIndex:0];
        if (![[ma firstObject] isEqualToString:@"front"]) return 20;
        sum = 0;
        for (id o in ma) if (![o isKindOfClass:[NSString class]]) sum += ((Item*)o)->tag;
        if (sum != 190) return 21;                          // 1+...+19

        // 5. dictionaries
        NSDictionary* d = @{ @"one": @1, @"two": @2, @"three": @3 };
        if ([d count] != 3 || [d[@"two"] intValue] != 2 || [d objectForKey:@"zzz"] != nil) return 22;
        int keys = 0;
        for (NSString* k in d) keys += [k length];
        if (keys != 11) return 23;                          // 3+3+5
        NSMutableDictionary* md = [NSMutableDictionary dictionary];
        md[@"k"] = @"v1";
        [md setObject:@"v2" forKey:@"k"];
        md[@"gone"] = @0;
        [md removeObjectForKey:@"gone"];
        if ([md count] != 1 || ![md[@"k"] isEqualToString:@"v2"]) return 24;
        NSDictionary* d2 = [NSDictionary dictionaryWithObjectsAndKeys:@"A", @"a", @"B", @"b", nil];
        if ([d2 count] != 2 || ![d2[@"b"] isEqualToString:@"B"]) return 25;
        if ([NSNull null] == nil) return 26;

        // 6. blocks
        __block int counter = 0;
        void (^inc)(int) = ^(int by) { counter += by; };
        inc(2);
        inc(3);
        if (counter != 5) return 27;
        int base = 10;
        int (^addBase)(int) = ^int(int x) { return x + base; };
        if (addBase(5) != 15) return 28;
        __block int visited = 0;
        [a enumerateObjectsUsingBlock:^(id obj, NSUInteger idx, BOOL* stop) { (void)obj; visited += (int)idx + 1; }];
        if (visited != 6) return 29;
        NSString* captured = [NSString stringWithFormat:@"cap%d", 1];
        NSString* (^get)(void) = ^NSString*(void) { return captured; };
        gKeep = get;                                        // strong global: ARC copies the block (objc_retainBlock)
        if (![get() isEqualToString:@"cap1"] || ![gKeep() isEqualToString:@"cap1"]) return 30;
        NSLog(@"NSLog line %d %@", 5, @"ok");
    }
    if (gDeallocs != 20) return 31;                         // the 20 Items were released with the array
    puts("foundation ok");
    return 42;
}
