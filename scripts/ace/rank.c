// Build with cc -std=c11 -O2 scripts/ace/rank.c -o ace-rank.
// Input on stdin: one contiguous retired block per line, optional decimal COUNT*
// followed by space-separated eight-digit hex instruction words.
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "../../Dependencies/Pinecone64/Sources/ARM64VizNative/ace/ace_plan.h"

typedef struct {
    unsigned token;
    uint64_t matches;
    uint64_t dispatch_savings;
} ranked_token;

static const char *const kind_names[ACE_KIND_COUNT] = {
    [ACE_ADDI]="ADDI", [ACE_SUBI]="SUBI", [ACE_ADD]="ADD", [ACE_SUB]="SUB",
    [ACE_AND]="AND", [ACE_ORR]="ORR", [ACE_EOR]="EOR", [ACE_MUL]="MUL",
    [ACE_MOVZ]="MOVZ", [ACE_MOVK]="MOVK", [ACE_SMULL]="SMULL",
    [ACE_LSRI]="LSRI", [ACE_ASRI]="ASRI", [ACE_SUB_ASR]="SUB_ASR",
    [ACE_MOV]="MOV", [ACE_ADD_LSL]="ADD_LSL",
    [ACE_ADRP]="ADRP", [ACE_CMPI]="CMPI", [ACE_CMPR]="CMPR", [ACE_BCOND]="BCOND",
};

// A zero digit marks the end. Unknown guest instructions break a sequence.
#define K ACE_KIND_COUNT
enum { SHAPES = K*K*K*K };
static ranked_token opportunities[SHAPES];

static int discover(const ace_ir *window, unsigned size, uint64_t weight) {
    unsigned shape = 0;
    for (unsigned n = 1; n <= size; ++n) {
        unsigned kind = window[size-n].kind;
        // Stateful patterns have dedicated PC, operand and exit guards.
        // Rank them through ace_match below. Automatic DSL proposals are
        // limited to straight-line register operations supported by the generator.
        if (!kind || kind >= ACE_ADRP) break;
        shape = shape * K + kind;
        if (n == 1) continue;
        ranked_token *r = &opportunities[shape];
        if (weight > (UINT64_MAX - r->dispatch_savings) / (n - 1)) return 0;
        r->token = shape;
        r->matches += weight;
        r->dispatch_savings += weight * (n - 1);
    }
    return 1;
}

static int descending(const void *lhs, const void *rhs) {
    const ranked_token *a = lhs, *b = rhs;
    if (a->dispatch_savings != b->dispatch_savings)
        return a->dispatch_savings > b->dispatch_savings ? -1 : 1;
    return (int)a->token - (int)b->token;
}

static int add_match(ranked_token *r, unsigned length, uint64_t weight) {
    if (weight > (UINT64_MAX - r->dispatch_savings) / (length - 1)) return 0;
    r->matches += weight;
    r->dispatch_savings += weight * (length - 1);
    return 1;
}

static int count_block(char *line, ranked_token *rows, ACEPlanCache *planner) {
    uint64_t weight = 1;
    ace_ir window[ACE_MAX_PATTERN];
    ACEPlanEntry entry = {0};
    unsigned size = 0;
    char *save = NULL;
    char *s = strtok_r(line, " \t\r\n", &save);
    if (s && s[strlen(s) - 1] == '*') {
        char *end = NULL;
        errno = 0;
        weight = strtoull(s, &end, 10);
        if (!isdigit((unsigned char)*s) || *end != '*' || end[1] || !weight || errno)
            return 0;
        s = strtok_r(NULL, " \t\r\n", &save);
        if (!s) return 0;
    }
    for (; s; s = strtok_r(NULL, " \t\r\n", &save)) {
        if (strlen(s) != 8 || strspn(s, "0123456789abcdefABCDEF") != 8) return 0;
        uint32_t word = (uint32_t)strtoul(s, NULL, 16);
        if (planner) {
            if (entry.plan.count == ACE_PLAN_LIMIT) return 0;
            entry.words[entry.plan.count++] = word;
            continue;
        }
        if (size == ACE_MAX_PATTERN) {
            memmove(window, window + 1, (size - 1) * sizeof(window[0]));
            --size;
        }
        window[size++] = ace_normalize(word);
        if (!discover(window, size, weight)) return 0;
        for (unsigned id = 1; id <= ACE_TOKEN_COUNT; ++id) {
            unsigned n = ace_patterns[id].length;
            if (size < n || !ace_match(id, window + size - n, n)) continue;
            if (!add_match(&rows[id - 1], n, weight)) return 0;
        }
    }
    if (planner && entry.plan.count) {
        ace_plan_build(planner, &entry);
        for (unsigned i = 0; i < entry.plan.step_count; ++i) {
            ACEPlanStep step = entry.plan.steps[i];
            if (!step.token) continue;
            if (!add_match(&rows[step.token - 1], step.length, weight)) return 0;
        }
    }
    return 1;
}

static void print_opportunities(void) {
    size_t count = 0;
    for (unsigned i = 0; i < SHAPES; ++i)
        if (opportunities[i].matches) opportunities[count++] = opportunities[i];
    qsort(opportunities, count, sizeof(opportunities[0]), descending);
    unsigned next_id = ACE_TOKEN_COUNT + 1;
    for (size_t i = 0; i < count; ++i) {
        unsigned shape = opportunities[i].token;
        uint8_t kinds[ACE_MAX_PATTERN] = {0};
        unsigned n = 0;
        while (shape) {
            kinds[n++] = shape % K;
            shape /= K;
        }
        unsigned id = 1;
        for (; id <= ACE_TOKEN_COUNT; ++id) {
            if (ace_patterns[id].length == n &&
                memcmp(ace_patterns[id].kinds, kinds, n) == 0) break;
        }
        if (id > ACE_TOKEN_COUNT) {
            printf("%u", next_id++);
            for (unsigned j = 0; j < n; ++j) printf(" %s", kind_names[kinds[j]]);
            printf(" # samples=%" PRIu64 " possible_savings=%" PRIu64 "\n",
                   opportunities[i].matches, opportunities[i].dispatch_savings);
        }
    }
}

int main(int argc, char **argv) {
    int suggest = argc == 2 && strcmp(argv[1], "--suggest") == 0;
    int plan = argc == 2 && strcmp(argv[1], "--plan") == 0;
    if (argc != 1 && !suggest && !plan) {
        fprintf(stderr, "Usage: ace-rank [--suggest | --plan] < blocks.txt\n");
        return 1;
    }
    ACEPlanCache *planner = plan ? ace_plan_cache_create() : NULL;
    if (plan && !planner) return 1;
    ranked_token rows[ACE_TOKEN_COUNT] = {0};
    for (unsigned i = 0; i < ACE_TOKEN_COUNT; ++i) rows[i].token = i + 1;
    char *line = NULL;
    size_t capacity = 0, number = 0;
    while (getline(&line, &capacity, stdin) >= 0) {
        ++number;
        if (!count_block(line, rows, planner)) {
            fprintf(stderr, "Invalid or overflowing block on line %zu\n", number);
            ace_plan_cache_free(planner);
            free(line);
            return 1;
        }
    }
    ace_plan_cache_free(planner);
    free(line);
    if (!feof(stdin) || ferror(stdin)) return 1;
    if (suggest) {
        print_opportunities();
        return ferror(stdout) != 0;
    }
    qsort(rows, ACE_TOKEN_COUNT, sizeof(rows[0]), descending);
    puts(plan ? "token\tplanned_matches\tplanned_dispatch_savings"
              : "token\tmatches\tpossible_dispatch_savings");
    for (unsigned i = 0; i < ACE_TOKEN_COUNT; ++i)
        printf("%u\t%" PRIu64 "\t%" PRIu64 "\n", rows[i].token,
               rows[i].matches, rows[i].dispatch_savings);
    return ferror(stdout) != 0;
}
