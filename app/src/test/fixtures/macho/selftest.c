// Self-test program for the iLayer Mach-O loader (Stage 3).
// Built for arm64-apple-ios with clang + ld64.lld (see build.sh); no SDK needed.
extern int puts(const char*);
extern long write(int, const void*, unsigned long);
extern void* malloc(unsigned long);
extern void free(void*);
extern unsigned long strlen(const char*);

int gval = 40;
int* gptr = &gval;                                        // rebase
const char* gstrs[] = {"alpha", "beta", "gamma"};         // rebases into __cstring
static int add2(int x) { return x + 2; }
static int dbl(int x) { return x * 2; }
int (*gfns[2])(int) = {add2, dbl};                        // rebases into __text
long (*gwrite)(int, const void*, unsigned long) = write;  // bind in a data pointer

int main(int argc, char** argv) {
    (void)argv;
    puts("hello from a Mach-O binary");                   // call through a lazy stub
    if (*gptr != 40) return 1;
    if (strlen(gstrs[2]) != 5) return 2;
    if (gfns[0](5) != 7 || gfns[1](5) != 10) return 3;
    char* p = (char*)malloc(16);
    if (!p) return 4;
    p[0] = 'x';
    free(p);
    gwrite(1, "direct write ok\n", 16);
    return 41 + argc;                                      // argc == 1 -> 42
}
