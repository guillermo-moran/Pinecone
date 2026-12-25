#ifndef PINECONE_ACE_PLAN_STORE_H
#define PINECONE_ACE_PLAN_STORE_H

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

/* Little-endian data: magic, dictionary fingerprint, record count, followed
 * by length-prefixed guest words and token IDs. Never deserialize C structs or
 * operands. Rebuild each operand from the exact instruction it will execute. */
enum { ACE_STORE_HEADER = 18, ACE_STORE_RECORD = 2 + ACE_PLAN_LIMIT * 6 };

static inline void ace_store_integer(uint8_t *out, uint64_t value, unsigned size) {
    for (unsigned i = 0; i < size; ++i) out[i] = (uint8_t)(value >> (8 * i));
}

static inline uint64_t ace_load_integer(const uint8_t *in, unsigned size) {
    uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i) value |= (uint64_t)in[i] << (8 * i);
    return value;
}

static inline bool ace_store_write(int fd, const uint8_t *bytes, size_t length) {
    while (length) {
        ssize_t wrote = write(fd, bytes, length);
        if (wrote < 0 && errno == EINTR) continue;
        if (wrote <= 0) return false;
        bytes += wrote;
        length -= (size_t)wrote;
    }
    return true;
}

/* Snapshot readers see either complete version even if two interpreters share
 * a workload directory. Temporary names are exclusive within each writer. */
static inline bool ace_store_replace(const char *path, const void *source,
                                     bool (*emit)(int, const void *)) {
    if (!source || !path || !*path) return false;
    size_t bytes = strlen(path);
    if (bytes > SIZE_MAX - 96) return false;
    char *temporary = malloc(bytes + 96);
    if (!temporary) return false;
    int fd = -1;
    for (unsigned attempt = 0; attempt < 16; ++attempt) {
        snprintf(temporary, bytes + 96, "%s.tmp.%ld.%u", path,
                 (long)getpid(), attempt);
        fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) {
        free(temporary);
        return false;
    }
    bool ok = emit(fd, source);
    if (ok) ok = fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    if (ok) ok = rename(temporary, path) == 0;
    if (!ok) unlink(temporary);
    free(temporary);
    return ok;
}

static inline bool ace_store_entries(int fd, const void *source) {
    const ACEPlanCache *cache = source;
    unsigned records = 0;
    for (unsigned i = 0; i < ACE_PLAN_SLOTS; ++i)
        records += cache->entries[i].active;
    uint8_t header[ACE_STORE_HEADER] = {'P','N','A','C','E',1,0,0};
    ace_store_integer(header + 8, ACE_DICTIONARY_VERSION, 8);
    ace_store_integer(header + 16, records, 2);
    bool ok = ace_store_write(fd, header, sizeof(header));
    for (unsigned i = 0; ok && i < ACE_PLAN_SLOTS; ++i) {
        const ACEPlanEntry *entry = &cache->entries[i];
        if (!entry->active) continue;
        uint8_t record[ACE_STORE_RECORD];
        record[0] = entry->plan.count;
        record[1] = entry->plan.step_count;
        unsigned pos = 2;
        for (unsigned j = 0; j < record[0]; ++j, pos += 4)
            ace_store_integer(record + pos, entry->words[j], 4);
        for (unsigned j = 0; j < record[1]; ++j, pos += 2)
            ace_store_integer(record + pos, entry->plan.steps[j].token, 2);
        ok = ace_store_write(fd, record, pos);
    }
    return ok;
}

static inline bool ace_plan_cache_save(const ACEPlanCache *cache, const char *path) {
    return ace_store_replace(path, cache, ace_store_entries);
}

static inline bool ace_store_read_record(FILE *file, ACEPlanCache *cache) {
    uint8_t lengths[2];
    if (fread(lengths, 1, 2, file) != 2) return false;
    unsigned count = lengths[0], steps = lengths[1];
    if (count < 2 || count > ACE_PLAN_LIMIT || !steps || steps >= count) return false;
    uint8_t payload[ACE_STORE_RECORD];
    size_t size = count * 4 + steps * 2;
    if (fread(payload, 1, size, file) != size) return false;
    uint32_t words[ACE_PLAN_LIMIT];
    for (unsigned i = 0; i < count; ++i)
        words[i] = (uint32_t)ace_load_integer(payload + 4 * i, 4);
    uint32_t hash = ace_plan_hash(words, count);
    bool found;
    unsigned slot = ace_plan_way(cache, hash, words, count, &found);
    ACEPlanEntry *entry = &cache->entries[slot];
    if (found || entry->active) return false;
    entry->hash = hash;
    ACEPlan *plan = &entry->plan;
    plan->count = (uint8_t)count;
    plan->step_count = (uint8_t)steps;
    plan->slot = (uint16_t)slot;
    memcpy(entry->words, words, count * sizeof(*words));
    for (unsigned i = 0; i < count; ++i) plan->ops[i] = ace_normalize(words[i]);
    unsigned offset = 0;
    for (unsigned i = 0; i < steps; ++i) {
        unsigned token = (unsigned)ace_load_integer(payload + count * 4 + i * 2, 2);
        if (token > ACE_TOKEN_COUNT || offset >= count) return false;
        unsigned available = count - offset;
        unsigned length = token ? ace_match(token, plan->ops + offset, available) : 1;
        if (!length || length > available) return false;
        plan->steps[i] = (ACEPlanStep){(uint16_t)token, (uint8_t)offset, (uint8_t)length};
        ace_plan_prepare_step(plan, i);
        offset += length;
    }
    if (offset != count) return false;
    entry->active = entry->compiled = true;
    return true;
}

static inline bool ace_plan_cache_load(ACEPlanCache *cache, const char *path) {
    if (!cache || !path || !*path) return false;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    uint8_t header[ACE_STORE_HEADER];
    static const uint8_t magic[8] = {'P','N','A','C','E',1,0,0};
    bool ok = fread(header, 1, sizeof(header), file) == sizeof(header) &&
              memcmp(header, magic, sizeof(magic)) == 0 &&
              ace_load_integer(header + 8, 8) == ACE_DICTIONARY_VERSION;
    unsigned records = ok ? (unsigned)ace_load_integer(header + 16, 2) : 0;
    ACEPlanCache *loaded = ok && records <= ACE_PLAN_SLOTS ? ace_plan_cache_create() : NULL;
    ok = loaded != NULL;
    for (unsigned i = 0; ok && i < records; ++i)
        ok = ace_store_read_record(file, loaded);
    if (ok) ok = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (ok) {
        memcpy(cache->entries, loaded->entries, sizeof(cache->entries));
        /* Snapshot records have no relationship to the live slot generations. */
        memset(cache->hints, 0, sizeof(cache->hints));
    }
    ace_plan_cache_free(loaded);
    return ok;
}
#endif
