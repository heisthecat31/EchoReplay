#pragma once
// Whose body is whose, in a recording that holds no network messages.
//
// Such a file has every player's body (the recorder's engine simulates them) as rows of a pool with no identity,
// and, separately, the engine's user table: each person's account, team, user index, when they were there, and
// their live stats. This joins the two. Nothing in the file states the answer, so it is worked out from:
//   - the pool handles themselves: the pool is compacted when someone leaves (the last row moves into the hole), so
//     a handle is first cut into tracks that follow one body;
//   - presence: a body is there while its person is in the table;
//   - team: at a round's start blue launches from -z and orange from +z;
//   - stats: when someone's stun, steal or interception count goes up they were by an opponent, and when their
//     save count does they were by a goal;
//   - the recorder: their own pose samples carry the heading their body must have;
//   - order: the pool and the user table are filled in the same order.
// Scored on recordings whose network messages give the true answer (hidden from it): the right person about 85% of
// the time, and what it gets wrong is nearly always two people of the same team swapped.

#include <stdint.h>

#include <vector>

#include "erv_api.h"

namespace erv_match {

enum MarkKind { kStun, kSteal, kIntercept, kSave };

struct Person {
    uint64_t account;
    uint32_t team;                    // 0 / 1
    bool recorder;
    std::vector<uint8_t> here;        // per keyframe: in the user table, on a team
    std::vector<uint32_t> index;      // per keyframe: their user index
    struct Mark { double t; int kind; };
    std::vector<Mark> marks;          // when one of their counts was seen to go up
};

struct Input {
    const std::vector<ErvBodySample>* bodies;        // sorted by t
    const std::vector<ErvPlayerSample>* poses;       // sorted by t; the recorder's own are the sampled ones
    const std::vector<ErvState>* states;             // sorted by t
    std::vector<double> keys;                        // keyframe times
    std::vector<Person> people;
};

// Per body sample: index into Input::people, or -1 (a body nobody explains, or not a pool body).
std::vector<int> Match(const Input& in);

}  // namespace erv_match
