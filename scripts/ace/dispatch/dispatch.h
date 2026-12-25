#ifndef PINECONE_DISPATCH_EXPERIMENT_H
#define PINECONE_DISPATCH_EXPERIMENT_H
#include <stddef.h>
#include <stdint.h>

/* The corpus is validated before timing. One token encodes two pure
 * register operations. It has no side exits between the operations. */
typedef struct {
    uint8_t rd, rn, rm, width;
    uint32_t immediate;
} Operand;
typedef struct {
    uint32_t shape;
    Operand a, b;
} Pair;
enum { ADDI_ADDI, MOV_MOV, ADDI_ADD, ADD_ADD, SHAPE_COUNT };

#define SHAPES(X) \
    X(ADDI_ADDI, addi, addi) \
    X(MOV_MOV, mov, mov) \
    X(ADDI_ADD, addi, add) \
    X(ADD_ADD, add, add)

static inline uint64_t narrow(uint64_t result, Operand op) {
    return op.width == 32 ? (uint32_t)result : result;
}
static inline uint64_t addi(Operand op, const uint64_t *x) {
    return narrow(x[op.rn] + op.immediate, op);
}
static inline uint64_t mov(Operand op, const uint64_t *x) {
    return narrow(x[op.rm], op);
}
static inline uint64_t add(Operand op, const uint64_t *x) {
    return narrow(x[op.rn] + x[op.rm], op);
}
#ifdef __cplusplus
extern "C" {
#endif
void dispatch(const Pair *pairs, size_t count, uint64_t x[31]);
#ifdef __cplusplus
}
#endif
#endif
