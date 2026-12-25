/* No SDK headers needed. Check an actual indirect musttail in an object
 * built for the requested target, separately for each calling convention. */
#ifdef USE_PRESERVE_NONE
#define CC __attribute__((preserve_none))
#else
#define CC
#endif
typedef unsigned long CC Handler(unsigned long);
extern Handler *probe_next;
__attribute__((noinline)) CC unsigned long probe(unsigned long n) {
    if (n == 0) return n;
    __attribute__((musttail)) return probe_next(n - 1);
}
