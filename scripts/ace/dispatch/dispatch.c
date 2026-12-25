#include "dispatch.h"

#define EXEC(first, second) \
    x[p->a.rd] = first(p->a, x); \
    x[p->b.rd] = second(p->b, x)

#if defined(THREADED_TAIL)
#if !__has_attribute(musttail)
#error Clang musttail is required for this variant
#endif
#if defined(USE_PRESERVE_NONE)
#if !__has_attribute(preserve_none)
#error preserve_none is unavailable
#endif
#define TAIL_CC __attribute__((preserve_none))
#else
#define TAIL_CC
#endif
typedef void TAIL_CC Tail(const Pair *, size_t, uint64_t *);
#define DECLARE(shape, first, second) static Tail tail_##shape;
SHAPES(DECLARE)
#define POINTER(shape, first, second) tail_##shape,
static Tail *const next[] = { SHAPES(POINTER) };

#define HANDLER(id, first, second) \
    static __attribute__((noinline)) TAIL_CC void tail_##id( \
            const Pair *p, size_t left, uint64_t *x) { \
        EXEC(first, second); \
        if (--left == 0) return; \
        ++p; \
        __attribute__((musttail)) return next[p->shape](p, left, x); \
    }
SHAPES(HANDLER)
void dispatch(const Pair *p, size_t left, uint64_t *x) {
    if (left) next[p->shape](p, left, x);
}

#elif defined(THREADED_GOTO)
void dispatch(const Pair *p, size_t left, uint64_t *x) {
#define LABEL(shape, first, second) &&label_##shape,
    static void *const next[] = { SHAPES(LABEL) };
    if (!left) return;
    goto *next[p->shape];
#define HANDLER(id, first, second) \
    label_##id: EXEC(first, second); \
        if (--left == 0) return; \
        ++p; goto *next[p->shape];
    SHAPES(HANDLER)
}
#else
void dispatch(const Pair *p, size_t left, uint64_t *x) {
    for (; left; --left, ++p) {
        switch (p->shape) {
#define CASE(shape, first, second) case shape: EXEC(first, second); break;
            SHAPES(CASE)
        }
    }
}
#endif
