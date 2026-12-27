// Unit test of runtime/hle/sound_list.c ( the logic is SkywardRecomp 00fa88f, MIT): an actor's sound list
// is walked only through nodes whose actor is the owner; a node of another actor ends the walk and the list is repaired.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uint64_t rt_sound_list_first(uint64_t head, uint64_t end);
uint64_t rt_sound_list_next(uint64_t cur, uint64_t end);

static uint64_t g_mem[512] __attribute__((aligned(16)));  // the "guest" memory: one mapped region
int kernel_data_regions(uint64_t *a, uint64_t *s, int max) { (void)max; a[0] = (uint64_t)(uintptr_t)g_mem; s[0] = sizeof g_mem; return 1; }
int rt_unit_heap_contains(uint64_t p, uint64_t len) { (void)p; (void)len; return 0; }

#define W(p, off) (*(uint64_t *)(uintptr_t)((p) + (off)))
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void) {
    uint64_t base = (uint64_t)(uintptr_t)g_mem;
    uint64_t owner = base, other = base + 0x400;          // two actors (owner + 0xd8 = the list sentinel)
    uint64_t end = owner + 0xd8, oend = other + 0xd8;
    uint64_t n1 = base + 0x200, n2 = base + 0x240, foreign = base + 0x2c0;
    // a good list: end -> n1 -> n2 -> end
    W(end, 0x20) = n2; W(end, 0x28) = n1; W(end, 0x30) = 2;
    W(n1, 8) = owner; W(n1, 0x20) = end; W(n1, 0x28) = n2;
    W(n2, 8) = owner; W(n2, 0x20) = n1; W(n2, 0x28) = end;
    CHECK(rt_sound_list_first(n1, end) == n1);
    CHECK(rt_sound_list_next(n1, end) == n2);
    CHECK(rt_sound_list_next(n2, end) == end);
    CHECK(W(end, 0x30) == 2);                              // a good list is not rewritten
    CHECK(rt_sound_list_first(end, end) == end);           // empty: the sentinel
    // n2's next runs on into another actor's list (the Bazaar corruption): the walk ends at n2, the list is repaired
    W(foreign, 8) = other; W(foreign, 0x28) = oend; W(n2, 0x28) = foreign;
    W(end, 0x30) = 3;
    CHECK(rt_sound_list_next(n1, end) == n2);
    CHECK(rt_sound_list_next(n2, end) == end);
    CHECK(W(n2, 0x28) == end && W(end, 0x20) == n2 && W(end, 0x30) == 2);
    // a head that is not the owner's own, a null and an unmapped pointer: the list is emptied
    W(end, 0x28) = foreign;
    CHECK(rt_sound_list_first(foreign, end) == end && W(end, 0x28) == end && W(end, 0x30) == 0);
    CHECK(rt_sound_list_first(0, end) == end);
    CHECK(rt_sound_list_first(0x1234560, end) == end);
    // a next pointer into unmapped memory
    W(n1, 0x28) = 0xdead0000; W(end, 0x28) = n1; W(end, 0x20) = n1;
    CHECK(rt_sound_list_next(n1, end) == end && W(n1, 0x28) == end);
    printf(fails ? "test_sound_list: %d FAILED\n" : "test_sound_list: ok\n", fails);
    return fails != 0;
}
