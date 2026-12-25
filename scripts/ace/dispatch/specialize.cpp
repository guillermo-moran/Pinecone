#include "dispatch.h"

using Operation = uint64_t (*)(Operand, const uint64_t *);
template<Operation First, Operation Second>
static inline void execute(const Pair &pair, uint64_t *x) {
    x[pair.a.rd] = First(pair.a, x);
    x[pair.b.rd] = Second(pair.b, x);
}
extern "C" void dispatch(const Pair *pairs, size_t n, uint64_t x[31]) {
    for (size_t i = 0; i < n; ++i) {
        switch (pairs[i].shape) {
#define CASE(shape, first, second) \
        case shape: execute<first, second>(pairs[i], x); break;
            SHAPES(CASE)
        }
    }
}
