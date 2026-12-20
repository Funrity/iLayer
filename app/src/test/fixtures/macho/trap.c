// Calls an import that no shim provides: the loader must bind it to a trap.
extern int puts(const char*);
extern int does_not_exist(void);
int main(void) {
    puts("about to call a missing function");
    return does_not_exist();
}
