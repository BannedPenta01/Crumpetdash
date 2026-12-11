#include <stdio.h>
#include <sys/mman.h>
#include <stdint.h>
#include <unistd.h>
int main(void) {
    void* at = (void*)(uintptr_t)0x2000000000ull;
    void* p = mmap(at, 0x40000000ull, PROT_NONE,
                   MAP_PRIVATE | MAP_ANON | MAP_NORESERVE
#ifdef MAP_FIXED_NOREPLACE
                   | MAP_FIXED_NOREPLACE
#endif
                   , -1, 0);
    printf("mmap asked %p got %p (%s)\n", at, p, p == (void*)-1 ? "FAIL" : "ok");
    long pagesize = sysconf(_SC_PAGESIZE);
    printf("page size %ld\n", pagesize);
    return 0;
}
