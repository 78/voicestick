#pragma once

#include "../control_write_queue.h"

#include <cassert>

namespace voicestick {

inline void TestRapidTapControlQueue() {
    using enum ControlUpdate;
    ControlWriteQueue queue;
    queue.Enqueue({{1}, {2}}, kWindowStart, 1, 3000);
    auto first = queue.TakeFrame();
    assert(first && first->payload == ByteVector{1} && first->state_rpc_id == 1);
    for (unsigned tap = 0; tap < 7; ++tap) {
        const auto id = 2 + 4 * tap;
        queue.Enqueue({{3}}, kDisplay, id);
        queue.Enqueue({{4}}, kDisplay, id + 1);
        queue.Enqueue({{5}}, kWindowStop, id + 2);
        queue.Enqueue({{6}}, kWindowStart, id + 3);
    }
    queue.Enqueue({{7}}); // An unrelated RPC must survive replacement.
    queue.Enqueue({{8}}, kDisplay, 30);
    assert(queue.Enqueue({{9}}, kWindowStart, 31) == 29);
    auto fragment = queue.TakeFrame();
    assert(fragment && fragment->payload == ByteVector{2} && !fragment->state_rpc_id);
    auto ordered = queue.TakeFrame();
    assert(ordered && ordered->payload == ByteVector{7});
    assert(!queue.TakeFrame());
    assert(!queue.FinishStateRpc(29));
    assert(queue.FinishStateRpc(1));
    auto start = queue.TakeFrame();
    assert(start && start->state_rpc_id == 31);
    assert(queue.FinishStateRpc(31));
    auto recording = queue.TakeFrame();
    assert(recording && recording->state_rpc_id == 30);

    queue.Enqueue({{10}}, kDisplay, 32);
    queue.Enqueue({{11}}, kWindowStop, 33);
    assert(queue.Enqueue({{12}}, kDisplay, 34) == 32);
    assert(!queue.TakeFrame());
    assert(queue.FinishStateRpc(30));
    auto idle = queue.TakeFrame();
    assert(idle && idle->state_rpc_id == 34);
    assert(queue.FinishStateRpc(34));
    auto stop = queue.TakeFrame();
    assert(stop && stop->state_rpc_id == 33);
    assert(queue.FinishStateRpc(33));
    assert(!queue.TakeFrame());
}

} // namespace voicestick
