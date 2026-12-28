// SPDX-License-Identifier: GPL-2.0-or-later
#include "adaptive-dispatch.hpp"
#include <cassert>

int main() {
    using Budget = pinecone::DispatchBudget;
    Budget busy, idle;
    for (unsigned i = 0; i < 6; ++i) {
        const auto steps = busy.next(1, false, i * 100);
        assert(steps == (i < 2 ? Budget::base : i < 4 ? Budget::base * 2 : Budget::limit));
        busy.record(true, i * 100, i * 100 + 50);
    }
    assert(idle.next(1, false, 600) == Budget::base);
    auto copy = busy;
    assert(copy.next(2, false, 600) == Budget::base);
    copy = busy;
    assert(copy.next(1, true, 600) == 1);
    assert(copy.next(1, false, 601) == Budget::base);
    copy = busy;
    copy.record(false, 600, 700);
    assert(copy.next(1, false, 710) == Budget::base);
    copy = busy;
    copy.record(true, 600, 5000600);
    assert(copy.next(1, false, 5000700) == Budget::base);
    assert(busy.next(1, false, 51000000) == Budget::base);
}
