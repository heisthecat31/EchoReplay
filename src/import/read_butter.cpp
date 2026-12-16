// .butter reader: Spark's compact recording (ButterReplays v3). A header with the player table, then chunks
// compressed on their own; each opens with a keyframe and goes on with frames stored as differences. A damaged
// chunk costs that chunk, and a file cut short (Spark closed mid-match) keeps everything before the cut. A player
// who joined after the header was written has an index past the table: kept, as a player with no account id.

#include <math.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <vector>

#include <miniz.h>
#include <zstd.h>

#include "import/basis.h"
#include "import/reader.h"
#include "import/readcommon.h"

namespace replay::import {
namespace {

constexpr uint16_t kKeyframe = 0xFEFC;
constexpr uint16_t kDelta = 0xFEFE;
constexpr size_t kMaxFileBytes = size_t(1) << 30;
constexpr size_t kMaxChunkBytes = size_t(256) << 20;   // inflated; a real one is under 1 MB
constexpr uint32_t kMaxChunks = 2000000;
constexpr int kBones = 23;

struct Bytes {
    const uint8_t* p;
    size_t size;
    size_t at = 0;
    bool ok = true;   // cleared by the first read past the end; every later read gives zeros

    const uint8_t* Take(size_t n) {
        static const uint8_t zeros[16] = {};
        if (!ok || size - at < n) {
            ok = false;
            return zeros;   // callers ask for 16 at most, or check ok
        }
        const uint8_t* r = p + at;
        at += n;
        return r;
    }
    template <class T>
    T Get() {
        T v;
        memcpy(&v, Take(sizeof v), sizeof v);
        return v;
    }
    uint8_t U8() { return Get<uint8_t>(); }
    float Half() {
        const uint16_t h = Get<uint16_t>();
        const int exponent = h >> 10 & 31, mantissa = h & 1023;
        const float v = exponent == 0    ? ldexpf(float(mantissa), -24)
                        : exponent == 31 ? (mantissa ? NAN : INFINITY)
                                         : ldexpf(float(mantissa + 1024), exponent - 25);
        return h & 0x8000 ? -v : v;
    }
    void Skip(size_t n) {
        if (!ok || size - at < n) ok = false;
        else at += n;
    }
    std::string Text() {
        std::string s;
        for (uint8_t c; ok && s.size() < 1024 && (c = U8()) != 0;) s += char(c);
        return s;
    }
    // SQLite4's variable length integer; the value is not needed, only its length
    void SkipVarint() {
        const uint8_t a = U8();
        if (a < 241) return;
        Skip(a <= 248 ? 1 : a == 249 ? 2 : size_t(a) - 247);
    }
    // smallest-three: which component was dropped in the low 2 bits, then the other three in 10 bits each
    void Quat(float q[4]) {
        const uint32_t v = Get<uint32_t>();
        const int dropped = int(v & 3);
        float sum = 0;
        for (int i = 0, shift = 2; i < 4; ++i) {
            if (i == dropped) continue;
            q[i] = float(double(v >> shift & 1023) / 1023.0 * 1.41421356 - 0.70710678);
            sum += q[i] * q[i];
            shift += 10;
        }
        q[dropped] = sqrtf(fmaxf(0.0f, 1.0f - sum));
        const float n = sqrtf(sum + q[dropped] * q[dropped]);
        for (int i = 0; i < 4; ++i) q[i] /= n;
    }
    void AddVec(float v[3]) {
        for (int i = 0; i < 3; ++i) v[i] += Half();
    }
};

bool Inflate(const uint8_t* p, size_t n, uint8_t compression, std::vector<uint8_t>& out) {
    out.clear();
    if (compression == 0) {
        out.assign(p, p + n);
        return true;
    }
    if (compression > 1) {   // 2..6: zstd at various levels
        ZSTD_DCtx* z = ZSTD_createDCtx();
        ZSTD_inBuffer in{p, n, 0};
        size_t hint = 1;
        while (z && (hint != 0 || in.pos < n)) {   // (zstd frames may follow one another)
            const size_t had = out.size(), room = had ? had : size_t(1) << 18;
            if (had > kMaxChunkBytes) {
                hint = 1;
                break;
            }
            out.resize(had + room);
            ZSTD_outBuffer to{out.data() + had, room, 0};
            const size_t before = in.pos;
            hint = ZSTD_decompressStream(z, &to, &in);
            out.resize(had + to.pos);
            if (ZSTD_isError(hint) || (hint != 0 && to.pos == 0 && in.pos == before)) break;
        }
        ZSTD_freeDCtx(z);
        return hint == 0;
    }
    if (n < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8) return false;   // gzip
    size_t at = 10;
    const uint8_t flags = p[3];
    if (flags & 4) at += 2 + size_t(p[10] | p[11] << 8);
    for (int names = (flags >> 3 & 1) + (flags >> 4 & 1); names > 0; --names) {
        while (at < n && p[at]) ++at;
        ++at;
    }
    if (flags & 2) at += 2;
    if (at + 8 > n) return false;
    uint32_t size;   // the trailer's inflated size
    memcpy(&size, p + n - 4, 4);
    if (size > kMaxChunkBytes) return false;
    out.resize(size_t(size) + 1);   // one spare byte: an overlong stream is caught, an empty one has a pointer
    return tinfl_decompress_mem_to_mem(out.data(), out.size(), p + at, n - at - 8, 0) == size ? (out.resize(size), true) : false;
}

GameStatus StatusOf(uint8_t b) {
    static constexpr GameStatus k[] = {GameStatus::Empty,     GameStatus::Empty,    GameStatus::PreMatch,       GameStatus::RoundStart,
                                       GameStatus::Playing,   GameStatus::Score,    GameStatus::RoundOver,      GameStatus::PostMatch,
                                       GameStatus::PreSuddenDeath, GameStatus::SuddenDeath, GameStatus::PostSuddenDeath};
    return b < sizeof k / sizeof *k ? k[b] : GameStatus::Empty;
}

void HoldOf(uint8_t b, Hold& hold, uint8_t& slot) {
    slot = kNotInFrame;
    hold = b >= 252 ? (b == 254 ? Hold::Geo : b == 253 ? Hold::Disc : Hold::None) : Hold::Player;
    if (hold == Hold::Player) slot = b;
}

struct Goal {
    uint8_t flags = 0, scorer = 0, assist = 0;
    float speed = 0, distance = 0;
    bool operator==(const Goal&) const = default;
};

// What a difference is taken from, per player. Counters wrap in the file, so they are kept signed here.
struct Known {
    bool present = false;
    int32_t stats[kStatCount] = {};
    SrcPlayer p{};
};

class Reader {
public:
    explicit Reader(SourceMatch& out) : out_(out), roster_(out.roster), known_(256), next_(256) {}

    bool Header(Bytes& b, uint8_t& compression, std::vector<uint32_t>& chunks) {
        b.Skip(2);   // keyframe interval
        compression = b.U8();
        b.Text();    // who recorded it
        const uint8_t* id = b.Take(16);
        SrcSession session{};
        _snprintf_s(session.id, sizeof session.id, _TRUNCATE, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", id[0], id[1],
                    id[2], id[3], id[4], id[5], id[6], id[7], id[8], id[9], id[10], id[11], id[12], id[13], id[14], id[15]);
        out_.sessions.push_back(session);
        b.Skip(4);   // server address
        people_.resize(b.U8());
        for (Person& p : people_) p.name = b.Text();
        for (Person& p : people_) p.userId = b.Get<uint64_t>();
        for (Person& p : people_) p.number = b.U8();
        for (Person& p : people_) p.level = b.U8();
        b.Skip(1);   // rounds in the match
        const uint8_t rounds = b.U8();
        blueRounds_ = rounds & 15, orangeRounds_ = rounds >> 4;
        const uint8_t map = b.U8();
        static constexpr const char* kMaps[] = {"uncoded",               "mpl_lobby_b2",     "mpl_arena_a",      "mpl_combat_fission",
                                                "mpl_combat_combustion", "mpl_combat_dyson", "mpl_combat_gauss", "mpl_tutorial_arena"};
        CopyText(out_.mapName, sizeof out_.mapName, kMaps[map >> 1 < 8 ? map >> 1 : 0]);
        out_.privateMatch = map & 1;
        arena_ = map >> 1 == 2, combat_ = map >> 1 >= 3 && map >> 1 <= 6;
        const uint32_t count = b.Get<uint32_t>();
        if (!b.ok || count > kMaxChunks || compression > 6) return false;
        for (uint32_t i = 0; i < count && b.ok; ++i) chunks.push_back(b.Get<uint32_t>());
        return b.ok;
    }

    // Every frame up to the first that does not decode. False when that came before the chunk's end.
    bool Chunk(Bytes b) {
        havePrevious_ = false;
        while (b.size - b.at >= 2) {
            const size_t frames = out_.frames.size(), players = out_.players.size(), events = out_.events.size();
            const uint16_t marker = b.Get<uint16_t>();
            if (marker != kKeyframe && marker != kDelta) return false;
            if (marker == kKeyframe) havePrevious_ = false;
            else if (!havePrevious_) return false;
            if (!Frame(b)) {
                out_.frames.resize(frames), out_.players.resize(players), out_.events.resize(events);
                havePrevious_ = false;
                return false;
            }
            havePrevious_ = true;
        }
        return true;
    }

private:
    struct Person {
        std::string name;
        uint64_t userId = kNoUser;
        uint8_t number = kNotInFrame, level = kNotInFrame;
    };

    Person* Find(uint8_t index) {   // 1-based; 0 is nobody
        if (index == 0) return nullptr;
        while (people_.size() < index) {
            people_.push_back({});
            people_.back().name = "Unknown player " + std::to_string(people_.size());
        }
        return &people_[index - 1u];
    }

    // The ten byte counters are differences cut to a byte, so one that went down comes back negative.
    static void Stats(Bytes& b, int32_t stats[kStatCount], float& possession) {
        static constexpr StatIndex kOrder[] = {kStatAssists, kStatBlocks, kStatCatches, kStatGoals,  kStatInterceptions,
                                               kStatPasses,  kStatPoints, kStatSaves,   kStatSteals, kStatShots};
        for (StatIndex i : kOrder) stats[i] += b.Get<int8_t>();
        possession += b.Half();
        stats[kStatStuns] += b.Get<uint16_t>();
    }

    bool Player(Bytes& b, uint8_t team) {
        const uint8_t index = b.U8();
        const Person* who = Find(index);
        Known k = havePrevious_ && known_[index].present ? known_[index] : Known{};
        const bool fresh = !k.present;
        SrcPlayer& p = k.p;
        if (fresh) {
            for (Pose* pose : {&p.head, &p.body, &p.lhand, &p.rhand}) pose->q[3] = 1.0f;
            p.holdLSlot = p.holdRSlot = kNotInFrame;
        }
        k.present = true;
        p.team = team;
        p.apiSlot = b.U8();
        p.userId = who ? who->userId : kNoUser;
        p.number = who ? who->number : kNotInFrame;
        p.level = who ? who->level : kNotInFrame;
        const uint8_t m = b.U8();
        p.possession = m & 1, p.blocking = m & 2, p.stunned = m & 4, p.invulnerable = m & 8, p.emote = m & 16;
        if (m & 32) Stats(b, k.stats, p.possessionTime);
        for (int i = 0; i < kStatCount; ++i) p.stats[i] = uint16_t(k.stats[i] < 0 ? 0 : k.stats[i] > 65535 ? 65535 : k.stats[i]);
        if (m & 64) {
            p.ping = int16_t(p.ping + b.Get<int16_t>());
            p.packetLoss += b.Half();
            if (arena_) HoldOf(b.U8(), p.holdL, p.holdLSlot), HoldOf(b.U8(), p.holdR, p.holdRSlot);
        }
        p.hasNet = true;
        if (m & 128) b.AddVec(p.vel);
        const uint8_t moved = b.U8();
        int bit = 0;
        for (Pose* pose : {&p.head, &p.body, &p.lhand, &p.rhand}) {
            if (moved >> bit++ & 1) b.AddVec(pose->pos);
            if (moved >> bit++ & 1) {
                float q[4];
                b.Quat(q);
                if (!fresh) AlignHemisphere(pose->q, q);
                memcpy(pose->q, q, sizeof q);
            }
            for (float v : pose->pos)
                if (!(fabsf(v) < 10000.0f)) return false;   // (NaN too) not a frame
        }
        if (combat_) b.Skip(1);   // loadout
        if (!b.ok) return false;
        next_[index] = k;
        if (!who) return true;    // a row for nobody
        p.rosterIndex = roster_.Intern(p.userId, who->name, p.number, p.level, team);
        if (p.rosterIndex == kNoSlot) return false;
        next_[index].p.rosterIndex = p.rosterIndex;
        out_.players.push_back(p);
        return true;
    }

    uint64_t UserOf(uint8_t index) {
        const Person* p = Find(index);
        if (p && p->userId == kNoUser) ++out_.stats.unresolvedPlayerRefs;
        return p ? p->userId : kNoUser;
    }

    bool Frame(Bytes& b) {
        // Everything not in this frame is as it was in the last one.
        SrcFrame f{};
        if (havePrevious_) f = out_.frames.back();
        else f.disc.pose.q[3] = 1.0f;
        f.disc.holderApiSlot = kNotInFrame;
        f.hasTeamStats = false;   // summed from the players
        f.blueRounds = blueRounds_, f.orangeRounds = orangeRounds_;

        if (havePrevious_) {
            f.tUs += int64_t(b.Get<uint16_t>()) * 1000;
        } else {
            const int64_t ms = b.Get<int64_t>();
            if (ms < 0 || ms > 32503680000000) return false;   // year 3000
            if (out_.frames.empty()) out_.epochUtcUs = ms * 1000;
            f.tUs = ms * 1000 - out_.epochUtcUs;
        }
        f.gameClock = b.Get<float>() + (havePrevious_ ? f.gameClock : 0.0f);
        const uint8_t m = b.U8();
        if (m & 1) {
            f.status = StatusOf(b.U8());
            if (arena_) f.bluePoints = b.U8(), f.orangePoints = b.U8();
            else if (combat_) f.bluePoints = uint16_t(fmaxf(0, b.Half())), f.orangePoints = uint16_t(fmaxf(0, b.Half()));
            b.Skip(1);   // controller shoulder buttons
        }
        if (m & 2) {
            b.Skip(1);   // who asked
            const uint8_t state = b.U8();
            f.pause = state == 1 ? PauseState::Paused : state == 2 ? PauseState::Unpausing : PauseState::Unpaused;
            b.Skip(4);
        }
        Goal goal = goal_;
        if (m & 4) {
            goal.flags = b.U8(), goal.scorer = b.U8(), goal.assist = b.U8();
            goal.speed = b.Half(), goal.distance = b.Half();
        }
        if (m & 8) b.Skip(26);    // the last throw's details
        if (m & 16) b.Skip(10);   // the recorder's own headset
        if (m & 32) {
            b.AddVec(f.disc.pose.pos);
            float q[4];
            b.Quat(q);
            if (havePrevious_) AlignHemisphere(f.disc.pose.q, q);
            memcpy(f.disc.pose.q, q, sizeof q);
            b.AddVec(f.disc.vel);
            for (float v : f.disc.pose.pos)
                if (!(fabsf(v) < 10000.0f)) return false;
        }
        if (m & 64) b.Skip(7);    // the combat payload
        if (m & 128) b.Skip(8), b.Text();   // a private match's rule change

        f.firstPlayer = uint32_t(out_.players.size());
        for (Known& k : next_) k.present = false;
        const uint8_t teams = b.U8();
        for (uint8_t t = 0; t < 3; ++t) {
            if (teams >> (t + 2) & 1) b.Skip(14);
            for (int n = b.U8(); n > 0; --n)
                if (!Player(b, t)) return false;
        }
        f.playerCount = uint32_t(out_.players.size() - f.firstPlayer);

        const uint8_t bones = b.U8();   // skeletons: not used, but what follows starts after them
        for (int n = bones & 1 ? bones >> 1 : 0; n > 0 && b.ok; --n) {
            uint32_t moved = 0, turned = 0;
            memcpy(&moved, b.Take(3), 3);
            memcpy(&turned, b.Take(3), 3);
            for (int i = 0; i < kBones; ++i)
                if (moved >> i & 1) b.SkipVarint(), b.SkipVarint(), b.SkipVarint();
            for (int i = 0; i < kBones; ++i)
                if (turned >> i & 1) b.Skip(4);
        }
        if (!b.ok || !isfinite(f.gameClock)) return false;

        f.firstEvent = uint32_t(out_.events.size());
        // The last goal is repeated in every frame and stands from before the recording: a change is a new one.
        if (haveGoal_ && !(goal == goal_)) {
            static constexpr const char* kTypes[] = {"unknown",   "BOUNCE SHOT", "INSIDE SHOT", "LONG BOUNCE SHOT", "LONG SHOT",
                                                     "SELF GOAL", "SLAM DUNK",   "BUMPER SHOT", "HEADBUTT"};
            SrcEvent e{};
            e.tUs = f.tUs;
            e.kind = SrcEventKind::GoalScored;
            e.a = UserOf(goal.scorer);
            e.b = UserOf(goal.assist);
            e.c = uint32_t((goal.flags & 3) == 3 ? kNotInFrame : goal.flags & 3) | uint32_t(goal.flags & 4 ? 3 : 2) << 8;
            e.f0 = goal.speed, e.f1 = goal.distance;
            const uint8_t type = goal.flags >> 3;
            CopyText(e.text, sizeof e.text, kTypes[type < 9 ? type : 0]);
            out_.events.push_back(e);
        }
        goal_ = goal, haveGoal_ = true;
        f.eventCount = uint32_t(out_.events.size() - f.firstEvent);
        out_.frames.push_back(f);
        known_.swap(next_);
        return true;
    }

    SourceMatch& out_;
    RosterBuilder roster_;
    std::vector<Person> people_;
    std::vector<Known> known_, next_;   // by player index, in the last frame and in this one
    bool havePrevious_ = false, haveGoal_ = false;
    Goal goal_;
    bool arena_ = false, combat_ = false;
    uint16_t blueRounds_ = 0, orangeRounds_ = 0;
};

// ---- uneven updates ----
// A server's recording saves 60 frames a second, but each player's position reaches it some 45 times a second: about
// every fourth frame repeats the one before, so the motion stops and then runs a third too fast. The real updates
// are kept, their times evened out, and the frames between them filled in.

constexpr int64_t kHeldUs = 120000;       // longer than this without an update is someone holding still
constexpr float kJumpM = 1.5f;            // between two updates: a respawn, not a move
constexpr int kEven = 6;                  // updates on each side that an update's time is averaged with
constexpr float kMovingMps = 1.0f;
constexpr double kUnevenShare = 0.1;      // of the frames in motion: below it the stamps are as good as it gets

struct Moving {
    uint32_t frame;
    Pose* pose[4];   // [0] decides what is an update
    const float* vel;
};

void EvenOut(const std::vector<SrcFrame>& frames, std::vector<Moving>& track, int poses) {
    struct Update {
        size_t at;      // into track
        double us;      // evened
        bool joins;     // moves on from the update before
        Pose pose[4];
    };
    auto stamp = [&](size_t i) { return frames[track[i].frame].tUs; };
    std::vector<Update> updates;
    size_t moving = 0, stuck = 0;
    for (size_t i = 0; i < track.size(); ++i) {
        const bool follows = i > 0 && track[i].frame == track[i - 1].frame + 1;
        bool same = follows;
        for (int k = 0; k < poses && same; ++k) same = memcmp(track[i].pose[k], track[i - 1].pose[k], sizeof(Pose)) == 0;
        if (follows && memcmp(track[i].pose[0]->pos, track[i - 1].pose[0]->pos, sizeof Pose::pos) == 0) {
            const float* v = track[i].vel;
            if (v[0] * v[0] + v[1] * v[1] + v[2] * v[2] > kMovingMps * kMovingMps) ++moving, ++stuck;
        } else {
            ++moving;
        }
        if (same) continue;
        Update u{i, double(stamp(i)), false, {}};
        for (int k = 0; k < poses; ++k) u.pose[k] = *track[i].pose[k];
        if (!updates.empty() && track[i].frame - track[updates.back().at].frame == i - updates.back().at) {
            const float *a = updates.back().pose[0].pos, *b = u.pose[0].pos;
            const float d[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]};
            u.joins = stamp(i) - stamp(updates.back().at) <= kHeldUs && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < kJumpM * kJumpM;
        }
        updates.push_back(u);
    }
    if (double(stuck) < kUnevenShare * double(moving)) return;

    for (size_t from = 0, to; from < updates.size(); from = to) {
        for (to = from + 1; to < updates.size() && updates[to].joins;) ++to;
        for (size_t i = from; i < to; ++i) {
            const size_t n = std::min({i - from, to - 1 - i, size_t(kEven)});   // as many on both sides, so a steady pace stays put
            double sum = 0;
            for (size_t j = i - n; j <= i + n; ++j) sum += double(stamp(updates[j].at) - stamp(updates[i].at));
            updates[i].us = double(stamp(updates[i].at)) + sum / double(2 * n + 1);
        }
    }
    size_t u = 0;
    for (size_t i = 0; i < track.size(); ++i) {
        const double t = double(stamp(i));
        // the update at or before this frame; never across a break, which stays on the frame it was on
        while (u + 1 < updates.size() && (updates[u + 1].joins ? updates[u + 1].us <= t : updates[u + 1].at <= i)) ++u;
        const bool between = u + 1 < updates.size() && updates[u + 1].joins && t > updates[u].us;
        const float f = between ? float((t - updates[u].us) / (updates[u + 1].us - updates[u].us)) : 0.0f;
        for (int k = 0; k < poses; ++k) {
            const Pose &a = updates[u].pose[k], &b = updates[between ? u + 1 : u].pose[k];
            Pose& out = *track[i].pose[k];
            for (int c = 0; c < 3; ++c) out.pos[c] = a.pos[c] + (b.pos[c] - a.pos[c]) * f;
            float dot = 0, length = 0;
            for (int c = 0; c < 4; ++c) dot += a.q[c] * b.q[c];
            for (int c = 0; c < 4; ++c) {
                out.q[c] = a.q[c] * (1 - f) + (dot < 0 ? -b.q[c] : b.q[c]) * f;
                length += out.q[c] * out.q[c];
            }
            length = sqrtf(length);
            for (int c = 0; c < 4; ++c) out.q[c] /= length;
        }
    }
}

void EvenOut(SourceMatch& m) {
    std::vector<std::vector<Moving>> tracks(m.roster.size() + 1);   // the disc last
    for (uint32_t i = 0; i < m.frames.size(); ++i) {
        SrcFrame& f = m.frames[i];
        tracks.back().push_back({i, {&f.disc.pose}, f.disc.vel});
        for (uint32_t j = f.firstPlayer; j < f.firstPlayer + f.playerCount; ++j) {
            SrcPlayer& p = m.players[j];
            std::vector<Moving>& track = tracks[p.rosterIndex];
            if (track.empty() || track.back().frame != i) track.push_back({i, {&p.head, &p.body, &p.lhand, &p.rhand}, p.vel});
        }
    }
    for (size_t i = 0; i < tracks.size(); ++i) EvenOut(m.frames, tracks[i], i + 1 < tracks.size() ? 4 : 1);
}

}  // namespace

Result ReadButter(const wchar_t* path, SourceMatch& out, Progress* progress, uint64_t maxModelBytes) {
    out = SourceMatch{};
    out.kind = SourceKind::Butter;
    SourceStream stream;
    const Result opened = stream.Open(path, out.stats);
    if (!opened.ok) return opened;
    std::vector<uint8_t> file;
    for (;;) {
        const size_t had = file.size();
        if (had > kMaxFileBytes) return Refuse(ResultCode::TooLarge, "the .butter file is over 1 GB");
        file.resize(had + (size_t(1) << 20));
        const size_t got = stream.Read(file.data() + had, file.size() - had);
        file.resize(had + got);
        if (got == 0) break;
    }
    if (stream.failed()) return stream.error();

    Bytes b{file.data(), file.size()};
    const uint8_t version = b.U8();
    if (!b.ok) return Refuse(ResultCode::Corrupt, "the .butter file is empty");
    if (version != 3) return Refuse(ResultCode::Container, "butter version %u is not supported, only 3 is", unsigned(version));
    Reader reader(out);
    uint8_t compression = 0;
    std::vector<uint32_t> chunks;
    if (!reader.Header(b, compression, chunks)) return Refuse(ResultCode::Corrupt, "the .butter header is damaged or cut short");

    std::vector<uint8_t> inflated;
    for (uint32_t size : chunks) {
        if (ProgressCancelled(progress)) return Refuse(ResultCode::Cancelled, "cancelled while reading");
        if (size == 0) continue;
        if (size > b.size - b.at) {
            out.stats.truncatedSource = true;
            break;
        }
        const uint8_t* p = file.data() + b.at;
        b.Skip(size);
        if (!Inflate(p, size, compression, inflated) || !reader.Chunk(Bytes{inflated.data(), inflated.size()})) ++out.stats.badLines;
        const Result budget = CheckModelBudget(out, maxModelBytes);
        if (!budget.ok) return budget;
        ProgressUpdate(progress, b.at, b.size);
    }
    out.stats.lines = uint32_t(out.frames.size()) + out.stats.badLines;
    if (out.frames.empty()) return Refuse(ResultCode::Corrupt, "no readable frames in %zu chunks", chunks.size());
    EvenOut(out);
    ProgressUpdate(progress, 1, 1);
    return Success();
}

}  // namespace replay::import
