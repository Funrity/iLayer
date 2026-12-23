// Never returns: the watchdog must interrupt it and say where it was.
extern int puts(const char*);
static volatile int spin;
__attribute__((noinline)) static void wait_forever(void) {
    for (;;) spin++;
}
int main(void) {
    puts("about to hang");
    wait_forever();
    return 0;
}
