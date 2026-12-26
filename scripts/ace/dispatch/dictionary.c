#include "dispatch.h"
#include "../../../Dependencies/Pinecone64/Sources/ARM64VizNative/ace/ace_dictionary.h"
extern ace_ir replay_ops[][2];
extern uint16_t replay_tokens[];
void dispatch(const Pair *pairs, size_t count, uint64_t x[31]) {
    (void)pairs;
    for (size_t i = 0; i < count; ++i)
        ace_execute(replay_tokens[i], replay_ops[i], x);
}
