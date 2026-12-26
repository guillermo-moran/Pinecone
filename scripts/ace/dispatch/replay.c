#define _POSIX_C_SOURCE 200809L
#include "dispatch.h"
#include "../../../Dependencies/Pinecone64/Sources/ARM64VizNative/ace/ace_dictionary.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <inttypes.h>

_Static_assert(sizeof(Pair) == 20 && offsetof(Pair, a) == 4 && offsetof(Pair, b) == 12,
               "update assembly offsets when the corpus ABI changes");
_Static_assert(sizeof(Operand) == 8 && offsetof(Operand, immediate) == 4, "operand ABI");

static Operand operand(ace_ir op) {
    return (Operand){op.rd, op.rn, op.rm, op.width,
                     op.kind == ACE_ADDI ? (uint32_t)ace_immediate(op) : 0};
}

static uint64_t nanos(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) abort();
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

enum { MAX_PAIRS = 65536 };
static Pair stream[MAX_PAIRS];
#ifdef DICTIONARY_CONTROL
ace_ir replay_ops[MAX_PAIRS][2];
uint16_t replay_tokens[MAX_PAIRS];
#endif
static const uint8_t kinds[SHAPE_COUNT][2] = {
    {ACE_ADDI, ACE_ADDI}, {ACE_MOV, ACE_MOV}, {ACE_ADDI, ACE_ADD}, {ACE_ADD, ACE_ADD}
};

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    char *end;
    long rounds = strtol(argv[2], &end, 10);
    if (*end || rounds < 1 || rounds > 1000000) return 2;
    FILE *file = fopen(argv[1], "r");
    if (!file) { perror(argv[1]); return 2; }
    uint64_t x[31], expected[31];
    for (unsigned i = 0; i < 31; ++i) x[i] = UINT64_C(0x9e3779b97f4a7c15) * (i + 1);
    memcpy(expected, x, sizeof x);
    size_t count = 0;
    uint32_t first, second;
    int fields;
    while ((fields = fscanf(file, "%" SCNx32 " %" SCNx32, &first, &second)) == 2) {
        if (count == MAX_PAIRS) return 2;
        ace_ir ops[] = {ace_normalize(first), ace_normalize(second)};
        unsigned shape = 0;
        while (shape < SHAPE_COUNT && (ops[0].kind != kinds[shape][0] ||
               ops[1].kind != kinds[shape][1])) ++shape;
        if (shape == SHAPE_COUNT) { fprintf(stderr, "unknown replay shape\n"); return 2; }
        unsigned token = 1;
        while (token <= ACE_TOKEN_COUNT && ace_match(token, ops, 2) != 2) ++token;
        if (token > ACE_TOKEN_COUNT) { fprintf(stderr, "missing dictionary pair\n"); return 2; }
#ifdef DICTIONARY_CONTROL
        memcpy(replay_ops[count], ops, sizeof ops);
        replay_tokens[count] = (uint16_t)token;
#endif
        stream[count++] = (Pair){shape, operand(ops[0]), operand(ops[1])};
        ace_execute(token, ops, expected);
    }
    if (!count || fields != EOF || ferror(file) || fclose(file)) return 2;
    dispatch(stream, count, x);
    if (memcmp(x, expected, sizeof x)) { fprintf(stderr, "register state differs\n"); return 1; }
    uint64_t start = nanos();
    for (long round = 0; round < rounds; ++round) dispatch(stream, count, x);
    uint64_t elapsed = nanos() - start;
    uint64_t digest = 0;
    for (unsigned i = 0; i < 31; ++i) digest = (digest ^ x[i]) * UINT64_C(1099511628211);
    printf("{\"nanoseconds\":%" PRIu64 ",\"guest_steps\":%" PRIu64
           ",\"digest\":\"%016" PRIx64 "\"}\n", elapsed, (uint64_t)rounds * count * 2, digest);
    return 0;
}
