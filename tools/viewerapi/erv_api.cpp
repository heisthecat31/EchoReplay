#define ERV_BUILD
#include "erv_api.h"
#include "bodymatch.h"

#include <string.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>
#include <unordered_map>
#include <vector>

#include "capture/capture_types.h"
#include "capture/keyframe.h"
#include "capture/manifestbuild.h"
#include "capture/streamcodec.h"
#include "events/lobbymsg.h"
#include "foundation/bitio/bitio.h"
#include "foundation/demofile/demofile.h"
#include "foundation/demofile/format.h"
#include "playback/core/goalfeed_facts.h"
#include "playback/core/recorded_loadout.h"
#include "playback/core/stunfeed_facts.h"
#include "playback/core/windowbuild.h"

using namespace replay;

struct ErvFile {
    ErvInfo info{};
    std::vector<ErvPlayer> players;
    std::vector<ErvPlayerSample> ps;
    std::vector<ErvBodySample> bs;
    std::vector<ErvState> states;
    std::vector<ErvEvent> events;
    std::vector<ErvVoice> voices;
    std::vector<std::vector<uint8_t>> voiceBytes;
    struct RawRow { uint64_t keyUs, first, last, platform; uint32_t entrant, generation, team, active; char name[40]; };
    std::vector<RawRow> rosterRaw;
    std::vector<ErvRosterRow> roster;
    struct Entrant { uint64_t platformCode, accountId; uint32_t entrant, generation, team; std::string name, plat; double t; };
    std::vector<Entrant> entrants;   // every SNSLobbyEntrantStatev2 on S_EVENT that names someone
    std::vector<ErvAccount> accounts;
    std::vector<ErvPlayerStats> stats;
    std::vector<ErvPlayerExtra> extra;   // parallel to ps
    ErvSources sources{};
    uint32_t localUser = 0xFFFFFFFFu;    // the recorder's own user id, as the local samples carry it
};

namespace {

thread_local std::string g_err;
constexpr uint32_t kTeamSocial = 3;   // the game's team id for a social lobby's members
constexpr uint32_t kTagComponent = 1;   // a body id naming a component (the disc is one)

template <class T>
T Load(const uint8_t* p, uint32_t off) {
    T v{};
    memcpy(&v, p + off, sizeof v);
    return v;
}

const StreamView* Usable(const DecodedChapter& dc, uint16_t stream) {
    const StreamView* sv = dc.Find(stream);
    return sv && sv->records && sv->bytes > capture::kBlockPrefixBytes ? sv : nullptr;
}

bitio::BitReader ReaderOf(const StreamView& sv) {
    return bitio::BitReader(sv.records + capture::kBlockPrefixBytes, sv.bytes - capture::kBlockPrefixBytes);
}

uint64_t PlaceEvent(uint64_t arrival, uint64_t first, uint64_t last, uint64_t tBegin, uint64_t tEnd) {
    const uint64_t span = tEnd > tBegin ? tEnd - tBegin : 0;
    if (span == 0) return tBegin;
    const uint64_t arrivalSpan = last > first ? last - first : 0;
    if (arrivalSpan == 0) return tBegin + span / 2;
    const uint64_t d = arrival > first ? arrival - first : 0;
    const uint64_t t = tBegin + (d >= arrivalSpan ? span - 1 : (span * d) / arrivalSpan);
    return t >= tEnd ? tEnd - 1 : t;
}

void Copy(char* dst, size_t cap, const char* src, size_t srcCap) {
    size_t n = 0;
    while (n < srcCap && src[n]) ++n;
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

// kKeyBlockRoster: {u16 count}{ u64 platformCode, accountId, sessionId, firstSeenUs, lastSeenUs,
// u16 entrantIndex, generation, team, marker, u8 active, hasProfileJson, u16 nameLen, name,
// u16 platLen, plat }
void ReadRoster(const DecodedChapter& dc, std::vector<ErvPlayer>& players, std::vector<ErvFile::RawRow>* raw = nullptr,
                uint64_t keyUs = 0, ErvSources* src = nullptr) {
    const StreamView* sv = dc.Find(kStreamKey);
    if (!sv || !sv->records || sv->bytes <= capture::kBlockPrefixBytes) return;
    static thread_local uint8_t blob[256 * 1024];
    bitio::BitReader r(sv->records + capture::kBlockPrefixBytes, sv->bytes - capture::kBlockPrefixBytes);
    uint16_t blobLen = 0;
    if (!capture::DecodeRawRecord(r, blob, sizeof blob, blobLen) || !blobLen) return;
    capture::KeyframeReader kr;
    if (!kr.Open(blob, blobLen)) return;
    uint16_t id = 0;
    const uint8_t* d = nullptr;
    uint32_t len = 0;
    while (kr.Next(id, d, len)) {
        if (id == capture::kKeyBlockTapRegistration && src && len >= 12) {
            src->taps_live = std::max<uint32_t>(src->taps_live, Load<uint16_t>(d, 0));
            src->taps_total = std::max<uint32_t>(src->taps_total, Load<uint16_t>(d, 10));
        }
        if (id != capture::kKeyBlockRoster || len < 2) continue;
        uint16_t count = Load<uint16_t>(d, 0);
        uint32_t at = 2;
        for (uint16_t i = 0; i < count; ++i) {
            if (at + 40 + 8 + 2 + 2 > len) return;
            const uint64_t platform = Load<uint64_t>(d, at + 0);
            const uint64_t firstUs = Load<uint64_t>(d, at + 24), lastUs = Load<uint64_t>(d, at + 32);
            const uint16_t entrant = Load<uint16_t>(d, at + 40);
            const uint16_t generation = Load<uint16_t>(d, at + 42);
            const uint16_t team = Load<uint16_t>(d, at + 44);
            const uint8_t active = d[at + 48];
            at += 50;
            const uint16_t nameLen = Load<uint16_t>(d, at);
            at += 2;
            if (at + nameLen + 2 > len) return;
            std::string name(reinterpret_cast<const char*>(d + at), nameLen);
            at += nameLen;
            const uint16_t platLen = Load<uint16_t>(d, at);
            at += 2 + platLen;
            if (raw) {
                ErvFile::RawRow rr{keyUs, firstUs, lastUs, platform, entrant, generation, team, active, {}};
                Copy(rr.name, sizeof rr.name, name.c_str(), name.size());
                raw->push_back(rr);
            }
            if (!active && name.empty()) continue;
            ErvPlayer* hit = nullptr;
            for (ErvPlayer& p : players)
                if (p.slot == entrant) hit = &p;
            if (!hit) {
                players.push_back(ErvPlayer{});
                hit = &players.back();
                hit->slot = entrant;
                hit->team = 0xFFFF;
            }
            // the last team they PLAYED on: someone who left or went idle reads as no team / spectator at the
            // end of the file, which said nothing about the match they were in
            const bool playing = active && (team == 0 || team == 1);
            const bool hadTeam = hit->team == 0 || hit->team == 1;
            if (playing || !hadTeam) hit->team = team;
            if (!name.empty()) Copy(hit->name, sizeof hit->name, name.c_str(), name.size());
        }
    }
}

// The engine's local body pool hands a freed entry to the next body that needs one, so in a lobby one pool handle
// carries several people in turn (it teleports at each hand-over), each a local copy of a body the wire already
// carries under its user id. Left in, those handles look like long unexplained tracks and one of them is taken for
// the recorder's own body. On a handle that changed owner, drop the samples that duplicate a wire user body at the
// same moment; a handle that never changed owner (the recorder's own) is left as it is. `bs` is sorted by t.
void DropReusedLocalCopies(std::vector<ErvBodySample>& bs) {
    constexpr float kTeleportM = 4.f, kSameM = 0.6f;
    constexpr double kSameS = 0.1;
    auto dist = [](const float* a, const float* b) {
        const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
        return std::sqrt(x * x + y * y + z * z);
    };
    auto empty = [](const ErvBodySample& b) { return b.com[0] == 0 && b.com[1] == 0 && b.com[2] == 0; };
    std::unordered_map<uint64_t, const ErvBodySample*> last;
    std::unordered_map<uint64_t, bool> reused;
    std::unordered_map<uint64_t, std::vector<size_t>> wire;   // user slot -> sample indices, in time order
    for (size_t i = 0; i < bs.size(); ++i) {
        const ErvBodySample& b = bs[i];
        if (empty(b)) continue;
        if (b.id_tag == 0) wire[b.id_value].push_back(i);
        if (b.id_tag != ERV_TAG_LOCAL) continue;
        auto& prev = last[b.id_value];
        if (prev && dist(prev->com, b.com) > kTeleportM) reused[b.id_value] = true;
        prev = &b;
    }
    if (reused.empty() || wire.empty()) return;
    auto duplicates = [&](const ErvBodySample& b) {
        for (const auto& [slot, idx] : wire) {
            auto it = std::lower_bound(idx.begin(), idx.end(), b.t - kSameS, [&](size_t k, double t) { return bs[k].t < t; });
            for (; it != idx.end() && bs[*it].t <= b.t + kSameS; ++it)
                if (dist(bs[*it].com, b.com) < kSameM) return true;
        }
        return false;
    };
    std::vector<uint8_t> drop(bs.size(), 0);
    for (size_t i = 0; i < bs.size(); ++i) {
        const ErvBodySample& b = bs[i];
        if (b.id_tag == ERV_TAG_LOCAL && reused.count(b.id_value) && !empty(b) && duplicates(b)) drop[i] = 1;
    }
    size_t w = 0;
    for (size_t i = 0; i < bs.size(); ++i)
        if (!drop[i]) bs[w++] = bs[i];
    bs.resize(w);
}

// A social lobby has several discs, and the wire names more than one of them with the same component id, so one id
// is in two or three places at once and a viewer drawing it sees one disc teleporting between them. Where an id is
// provably in two places at the same moment, its samples are split into continuous tracks (each sample joins the
// track whose predicted position it is nearest), track k > 0 reported as id_value | k << 16. An id that is never
// in two places at once (an arena's disc, even when it resets after a goal) is left as it is. `bs` is sorted by t.
void SplitSharedComponents(std::vector<ErvBodySample>& bs) {
    constexpr double kSameS = 0.005, kTrackLostS = 1.0;
    constexpr float kApartM = 3.f, kGateM = 2.5f;
    auto dist = [](const float* a, const float* b) {
        const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
        return std::sqrt(x * x + y * y + z * z);
    };
    std::unordered_map<uint64_t, std::vector<size_t>> byId;
    for (size_t i = 0; i < bs.size(); ++i) {
        const ErvBodySample& b = bs[i];
        if (b.id_tag == kTagComponent && !b.sampled && !(b.com[0] == 0 && b.com[1] == 0 && b.com[2] == 0)) byId[b.id_value].push_back(i);
    }
    for (auto& [id, idx] : byId) {
        size_t conflicts = 0;
        for (size_t k = 1; k < idx.size(); ++k)
            if (bs[idx[k]].t - bs[idx[k - 1]].t < kSameS && dist(bs[idx[k]].com, bs[idx[k - 1]].com) > kApartM) ++conflicts;
        if (conflicts < 10) continue;   // one body (a stray duplicate or two is not a second disc)
        struct Track { double t; float p[3], v[3]; };
        std::vector<Track> tracks;
        for (size_t i : idx) {
            ErvBodySample& b = bs[i];
            int best = -1;
            float bestD = kGateM;
            for (size_t k = 0; k < tracks.size(); ++k) {
                const Track& tr = tracks[k];
                const double dt = b.t - tr.t;
                if (dt > kTrackLostS) continue;
                float pred[3];
                for (int a = 0; a < 3; ++a) pred[a] = tr.p[a] + tr.v[a] * float(dt);
                const float d = std::min(dist(pred, b.com), dist(tr.p, b.com));
                if (d < bestD) bestD = d, best = int(k);
            }
            if (best < 0) {
                // reuse a lost track's number before opening a new one, so a disc that resets keeps few ids
                for (size_t k = 0; k < tracks.size() && best < 0; ++k)
                    if (b.t - tracks[k].t > kTrackLostS) best = int(k);
                if (best < 0) {
                    best = int(tracks.size());
                    tracks.push_back({});
                }
            }
            Track& tr = tracks[size_t(best)];
            tr.t = b.t;
            memcpy(tr.p, b.com, sizeof tr.p);
            memcpy(tr.v, b.vel, sizeof tr.v);
            if (best > 0) b.id_value = id | (uint64_t(best) << 16);
        }
    }
}

// A match's players, one per user id the wire carries, with the teams the game's own events give them.
//
// The keyframe roster cannot be trusted for this. Its named rows come from the lobby tracker, whose entrant
// numbers are another index space from the user slots (chapterbuilder.cpp: a match between them "is a
// coincidence, not a person"), and which can still hold the social lobby the recorder came from. Its locally
// scanned rows are the real people but carry the engine's user INDEX and, on builds where the name read
// refuses, no name. The events are the game's word: a goal names its scorer's (and assister's) team; a stun's
// victim and puncher are on opposite teams.
//
// So: teams from the events, falling back to the roster. A lobby name is kept only where its row's team agrees
// with that (never a social-team row in a match); a slot nothing names stays unnamed rather than misnamed. The
// recorder's own slot -- in the events, with no wire samples of its own (its samples are the local ones) --
// becomes ERV_SLOT_LOCAL, and the events are rewritten to say so.
// The latest SNSLobbyEntrantStatev2 per user id. These are the game's own messages about each entrant, and their
// {entrantIndex, generation} is the user id the wire uses: the best word on who someone is. (The keyframe's lobby
// rows are the recorder's table built from the same messages, but a full table stops taking new entrants, so a
// match after a busy social lobby can be missing from it entirely.)
std::unordered_map<uint32_t, const ErvFile::Entrant*> LatestEntrants(const ErvFile& f) {
    std::unordered_map<uint32_t, const ErvFile::Entrant*> out;
    for (const ErvFile::Entrant& e : f.entrants) {
        const uint32_t id = e.entrant | (e.generation << 16);
        auto [it, fresh] = out.emplace(id, &e);
        if (!fresh && e.t >= it->second->t) it->second = &e;
    }
    return out;
}

void PlayersFromWire(ErvFile& f) {
    constexpr uint32_t kNone = 0xFFFFFFFFu;
    std::unordered_map<uint32_t, uint32_t> team;   // slot -> 0 / 1
    for (const ErvEvent& e : f.events) {
        if (e.kind != ERV_EVENT_GOAL || e.team > 1) continue;
        if (e.a != kNone) team[e.a] = e.team;
        if (e.b != kNone) team[e.b] = e.team;
    }
    for (bool grew = true; grew;) {
        grew = false;
        for (const ErvEvent& e : f.events) {
            if (e.kind != ERV_EVENT_STUN || e.a == kNone || e.b == kNone || e.a == e.b) continue;
            const auto ta = team.find(e.a), tb = team.find(e.b);
            if (ta != team.end() && tb == team.end()) team[e.b] = 1 - ta->second, grew = true;
            else if (tb != team.end() && ta == team.end()) team[e.a] = 1 - tb->second, grew = true;
        }
    }

    std::vector<uint32_t> wire;   // user ids with samples of their own
    for (const ErvPlayerSample& s : f.ps)
        if (!s.sampled && s.slot != ERV_SLOT_LOCAL) wire.push_back(s.slot);
    for (const ErvBodySample& b : f.bs)
        if (b.id_tag == 0) wire.push_back(uint32_t(b.id_value));
    std::sort(wire.begin(), wire.end());
    wire.erase(std::unique(wire.begin(), wire.end()), wire.end());
    if (wire.empty()) return;
    auto onWire = [&](uint32_t id) { return std::binary_search(wire.begin(), wire.end(), id); };

    // the recorder: the one slot the events name that has no samples on the wire
    uint32_t recorder = kNone;
    int unsampled = 0;
    for (const auto& [slot, t] : team)
        if (!onWire(slot)) recorder = slot, ++unsampled;
    if (unsampled != 1) recorder = kNone;

    const auto said = LatestEntrants(f);
    std::vector<ErvPlayer> out;
    for (uint32_t id : wire) {
        ErvPlayer p{id, 0xFFFF, {}};
        const ErvPlayer* named = nullptr;
        for (const ErvPlayer& q : f.players)
            if (q.slot == id) named = &q;
        const auto msg = said.find(id);
        const auto t = team.find(id);
        if (t != team.end()) p.team = t->second;
        else if (msg != said.end() && msg->second->team <= 1) p.team = msg->second->team;
        else if (named && named->team <= 2) p.team = named->team;
        else p.team = ERV_TEAM_OTHER;
        if (msg != said.end()) Copy(p.name, sizeof p.name, msg->second->name.c_str(), msg->second->name.size());
        else if (named && named->team != kTeamSocial && (t == team.end() || named->team == t->second))
            memcpy(p.name, named->name, sizeof p.name);
        out.push_back(p);
    }
    if (recorder != kNone) {
        out.push_back(ErvPlayer{ERV_SLOT_LOCAL, team[recorder], {}});
        for (ErvEvent& e : f.events) {
            if (e.a == recorder) e.a = ERV_SLOT_LOCAL;
            if (e.b == recorder) e.b = ERV_SLOT_LOCAL;
        }
    }
    f.players = std::move(out);
}

// A roster row from the recorder's own scan of the engine's user table carries the account id and the user INDEX;
// one from the lobby tracker carries a platform code (1..8) there. Index 0 is always the local player.
constexpr uint64_t kMaxPlatformCode = 0xFF;
bool IsScanRow(const ErvFile::RawRow& r) { return r.platform > kMaxPlatformCode; }

uint64_t RecorderAccount(const ErvFile& f) {
    std::unordered_map<uint64_t, int> n;
    uint64_t best = 0;
    for (const ErvFile::RawRow& r : f.rosterRaw)
        if (IsScanRow(r) && r.active && r.entrant == 0 && ++n[r.platform] > n[best]) best = r.platform;
    return best;
}

void AddAccount(ErvFile& f, uint64_t platform, uint32_t slot, const std::string& name, uint32_t guess = 0) {
    for (ErvAccount& a : f.accounts) {
        if (a.platform_id != platform || (a.slot != slot && a.slot != 0xFFFFFFFFu)) continue;
        if (a.slot == 0xFFFFFFFFu) a.slot = slot;
        if (!name.empty()) Copy(a.name, sizeof a.name, name.c_str(), name.size());
        return;
    }
    ErvAccount a{platform, slot, guess, {}};
    Copy(a.name, sizeof a.name, name.c_str(), name.size());
    f.accounts.push_back(a);
}

// Accounts for a file with network messages: the entrant messages carry {user id, account, name} together.
void AccountsFromEntrants(ErvFile& f) {
    for (const ErvFile::Entrant& e : f.entrants) {   // in file order, so the last name said wins
        const uint32_t id = e.entrant | (e.generation << 16);
        uint32_t slot = 0xFFFFFFFFu;
        for (const ErvPlayer& p : f.players)
            if (p.slot == id) slot = id;
        AddAccount(f, e.accountId, slot, e.name);
    }
}

// The players of a file that holds no network messages (ErvSources::taps_live 0): the people are the engine's user
// table (account, team, when they were there), their user ids come from the manifest, and their bodies are matched
// to them (bodymatch.h) and rewritten as that user's. Needs every stream sorted. False when the file has no table.
bool PlayersFromRoster(ErvFile& f, const Manifest& m, double t0Us) {
    erv_match::Input in;
    in.bodies = &f.bs, in.poses = &f.ps, in.states = &f.states;
    std::vector<uint64_t> keyUs;
    for (const ErvFile::RawRow& r : f.rosterRaw)
        if (keyUs.empty() || keyUs.back() != r.keyUs) keyUs.push_back(r.keyUs);
    for (uint64_t k : keyUs) in.keys.push_back((double(k) - t0Us) / 1e6);
    const uint64_t me = RecorderAccount(f);
    size_t k = 0;
    std::unordered_map<uint64_t, size_t> who;
    std::vector<std::array<int, 2>> teams;
    for (const ErvFile::RawRow& r : f.rosterRaw) {
        while (keyUs[k] != r.keyUs) ++k;
        if (!IsScanRow(r) || !r.active || r.team > 1) continue;
        const auto [it, fresh] = who.emplace(r.platform, in.people.size());
        if (fresh) {
            in.people.push_back({r.platform, r.team, r.platform == me, std::vector<uint8_t>(keyUs.size(), 0),
                                 std::vector<uint32_t>(keyUs.size(), 0), {}});
            teams.push_back({0, 0});
        }
        in.people[it->second].here[k] = 1;
        in.people[it->second].index[k] = r.entrant;
        ++teams[it->second][r.team];
    }
    if (in.people.empty()) return false;
    for (size_t i = 0; i < in.people.size(); ++i) in.people[i].team = teams[i][1] > teams[i][0] ? 1 : 0;
    std::unordered_map<uint64_t, std::array<int32_t, 4>> counts;
    for (const ErvPlayerStats& s : f.stats) {
        const auto it = who.find(s.platform_id);
        if (it == who.end() || s.stuns < 0) continue;
        const std::array<int32_t, 4> now{s.stuns, s.steals, s.interceptions, s.saves};   // in MarkKind order
        const auto [c, fresh] = counts.emplace(s.platform_id, now);
        for (size_t i = 0; i < now.size() && !fresh; ++i)
            if (now[i] > c->second[i]) in.people[it->second].marks.push_back({s.t, int(i)});
        c->second = now;
    }
    const std::vector<int> person = erv_match::Match(in);

    std::vector<uint32_t> slot(in.people.size());
    uint32_t unnamed = 0x100;   // no engine slot is this high: someone the manifest's table had no room for
    for (size_t i = 0; i < in.people.size(); ++i) {
        slot[i] = 0xFFFFFFFFu;
        for (size_t j = 0; j < m.playerCount; ++j)
            if (m.players[j].xplatformId == in.people[i].account)
                slot[i] = uint32_t(m.players[j].userSlot) | (uint32_t(m.players[j].generation) << 16);
        if (slot[i] == 0xFFFFFFFFu) slot[i] = unnamed++;
        if (in.people[i].recorder) slot[i] = ERV_SLOT_LOCAL;
    }
    std::vector<ErvBodySample> bs;
    std::vector<uint8_t> seen(in.people.size(), 0);
    for (size_t i = 0; i < f.bs.size(); ++i) {
        ErvBodySample b = f.bs[i];
        if (b.id_tag == ERV_TAG_LOCAL) {
            if (person[i] < 0) continue;
            b.id_tag = 0, b.id_value = slot[size_t(person[i])];
            seen[size_t(person[i])] = 1;
        }
        bs.push_back(b);
    }
    f.bs.swap(bs);
    f.players.clear();
    for (size_t i = 0; i < in.people.size(); ++i) {
        f.players.push_back(ErvPlayer{slot[i], in.people[i].team, {}});
        AddAccount(f, in.people[i].account, slot[i], {}, in.people[i].recorder ? 0 : 1);
    }
    return true;
}

// Which player each stats record is about.
void ResolveStats(ErvFile& f) {
    std::unordered_map<uint64_t, uint32_t> slot;
    for (const ErvAccount& a : f.accounts)
        if (a.slot != 0xFFFFFFFFu) slot[a.platform_id] = a.slot;
    for (ErvPlayerStats& s : f.stats)
        if (const auto it = slot.find(s.platform_id); s.platform_id && it != slot.end()) s.slot = it->second;
}

}  // namespace

extern "C" {

int erv_version(void) { return ERV_API_VERSION; }
const char* erv_last_error(void) { return g_err.c_str(); }

ErvFile* erv_open(const wchar_t* path) {
    g_err.clear();
    DemoReader r;
    if (!r.Open(path)) {
        g_err = r.RefusalReason() ? r.RefusalReason() : "cannot open";
        return nullptr;
    }
    auto* f = new ErvFile();
    const Manifest& m = r.GetManifest();
    f->info.level_id = m.levelId;
    f->info.gametype_id = m.gametypeId;
    f->info.t0_us = m.t0Us;
    f->info.imported = (r.FileFlags() & kFlagImported) ? 1 : 0;
    f->info.recovered = r.WasRecovered() ? 1 : 0;

    uint64_t begin = UINT64_MAX, end = 0;
    for (size_t i = 0; i < r.ChapterCount(); ++i) {
        const ChapterKey k = r.ChapterAt(i);
        if (k.section != kSectionCore) continue;
        begin = std::min(begin, k.tBeginUs);
        end = std::max(end, k.tEndUs);
    }
    if (begin == UINT64_MAX) {
        g_err = "the file has no CORE chapters";
        delete f;
        return nullptr;
    }
    f->info.duration_s = (end - begin) / 1e6;
    auto T = [begin](uint64_t us) { return us >= begin ? (us - begin) / 1e6 : -((begin - us) / 1e6); };

    for (size_t i = 0; i < m.playerCount; ++i) {
        const PlayerRecord& p = m.players[i];
        ErvPlayer e{};
        e.slot = uint32_t(p.userSlot) | (uint32_t(p.generation) << 16);
        e.team = p.extended ? p.teamId16 : p.teamId;
        if (p.extended && p.displayNameFull[0]) Copy(e.name, sizeof e.name, p.displayNameFull, sizeof p.displayNameFull);
        else Copy(e.name, sizeof e.name, p.displayName, sizeof p.displayName);
        f->players.push_back(e);
    }

    playback::TrackScan scan;
    const char* why = nullptr;
    const bool haveClocks = playback::ScanTrackSources(r, scan, &why);

    namespace sf = replay::stunfeed_facts;
    namespace gf = replay::goalfeed_facts;
    const char* tapNames[] = {"SR15StunPlayerMsg", "SR15NetReliablePostScoreUpdate", "SNSLobbyEntrantStatev2"};
    uint16_t tapIndex[3] = {capture::kTapTypeIndexNone, capture::kTapTypeIndexNone, capture::kTapTypeIndexNone};
    static thread_local uint8_t keyblob[identity::kTapTableScratchBytes];
    static thread_local uint8_t body[capture::kMaxEventBodyBytes];
    static thread_local uint8_t scratch[capture::kRawRecordCap];
    static thread_local uint8_t voipBuf[sizeof(capture::VoipRec) + 0x10000];

    for (size_t i = 0; i < r.ChapterCount(); ++i) {
        const ChapterKey key = r.ChapterAt(i);
        DecodedChapter dc{};
        if (!r.DecodeChapter(i, dc)) continue;

        if (key.section == kSectionVoip) {
            const StreamView* v = Usable(dc, kStreamVoip);
            if (!v) continue;
            bitio::BitReader br = ReaderOf(*v);
            for (uint32_t n = 0; n < v->recordCount; ++n) {
                uint16_t len = 0;
                if (!capture::DecodeRawRecord(br, voipBuf, sizeof voipBuf, len) || len < sizeof(capture::VoipRec)) break;
                capture::VoipRec rec{};
                memcpy(&rec, voipBuf, sizeof rec);
                const uint32_t bytes = std::min<uint32_t>(rec.bodyBytes, len - uint32_t(sizeof rec));
                f->voiceBytes.emplace_back(voipBuf + sizeof rec, voipBuf + sizeof rec + bytes);
                ErvVoice e{};
                e.t = T(rec.tUs);
                e.slot = rec.speakerSlot;   // {slot, generation}
                e.bytes = bytes;
                f->voices.push_back(e);
            }
            continue;
        }
        if (key.section != kSectionCore) continue;
        ReadRoster(dc, f->players, &f->rosterRaw, key.tBeginUs, &f->sources);

        // players
        for (const bool sampled : {false, true}) {
            const StreamView* sv = Usable(dc, sampled ? kStreamPlayerSampled : kStreamPlayerWire);
            if (!sv) continue;
            bitio::BitReader br = ReaderOf(*sv);
            capture::PlayerDecoder dec(sampled);
            for (uint32_t n = 0; n < sv->recordCount; ++n) {
                capture::DecodedPlayer d{};
                if (!dec.Decode(br, d, scratch, sizeof scratch)) break;
                if (d.verbatim && (sampled || !playback::RecoverWireVerbatim(d))) continue;
                const capture::PlayerFrame& p = d.frame;
                const bool hasHeader = (p.fill & capture::kFillHeader) != 0;
                uint32_t slot = ERV_SLOT_LOCAL;   // the local per-frame sample: the recorder's own
                uint64_t t = d.stampUs;
                if (!sampled) {
                    const uint32_t user = uint32_t(p.hdr0);
                    if (!hasHeader || user == UINT32_MAX) continue;
                    slot = user;   // {slot, generation}
                    if (!haveClocks || !scan.clocks.ToCaptureUs(p.hdr0, d.stampUs, t)) continue;
                }
                ErvPlayerSample s{};
                s.t = T(t);
                s.slot = slot;
                memcpy(s.head_q, p.hmdOri, sizeof s.head_q);
                memcpy(s.l_q, p.lHandOri, sizeof s.l_q);
                memcpy(s.r_q, p.rHandOri, sizeof s.r_q);
                memcpy(s.l_off, p.lHandOff, sizeof s.l_off);
                memcpy(s.r_off, p.rHandOff, sizeof s.r_off);
                s.trig_l = p.trigL;
                s.trig_r = p.trigR;
                s.hold_l = p.holdLSlot;
                s.hold_r = p.holdRSlot;
                s.bits = p.bits28;
                s.sampled = sampled ? 1 : 0;
                f->ps.push_back(s);
                ErvPlayerExtra x{};
                memcpy(x.ref_vel, p.refVel, sizeof x.ref_vel);
                x.bend_back = p.bendBack, x.bend_fwd = p.bendFwd, x.rest_height = p.restPoseHeight;
                x.hold_l_gen = p.holdLGen, x.hold_r_gen = p.holdRGen, x.anchor = p.anchor;
                f->extra.push_back(x);
                if (sampled && hasHeader && uint32_t(p.hdr0) != UINT32_MAX) f->localUser = uint32_t(p.hdr0);
                if (!sampled) ++f->sources.wire_player_samples;
            }
        }
        // bodies
        for (const bool sampled : {false, true}) {
            const StreamView* sv = Usable(dc, sampled ? kStreamBodySampled : kStreamBodyWire);
            if (!sv) continue;
            bitio::BitReader br = ReaderOf(*sv);
            capture::BodyDecoder dec(sampled);
            for (uint32_t n = 0; n < sv->recordCount; ++n) {
                capture::DecodedBody d{};
                if (!dec.Decode(br, d, scratch, sizeof scratch)) break;
                if (d.verbatim && (sampled || !playback::RecoverWireVerbatim(d))) continue;
                const capture::BodyFrame& b = d.frame;
                const bool hasHeader = (b.fill & capture::kFillBodyHeader) != 0;
                uint64_t t = d.stampUs;
                if (!sampled && (!hasHeader || !haveClocks || !scan.clocks.ToCaptureUs(b.hdr0, d.stampUs, t))) continue;
                uint32_t tag = b.idTag;
                uint64_t value = b.idValue;
                if (!sampled) {
                    if ((b.fill & capture::kFillBodyIdValue) == 0) continue;
                    tag = uint32_t(b.idValue >> 32);
                    if (tag < playback::kBodyIdTagNetIdMin) value = b.idValue & UINT32_MAX;                } else if (!capture::BodyIdentityResolvable(b.fill)) {
                    if (b.idValue != 0) continue;
                    tag = ERV_TAG_LOCAL;   // no net identity: a locally simulated body (the recorder's own)
                    value = d.entity;
                }
                ErvBodySample s{};
                s.t = T(t);
                s.id_tag = tag;
                s.id_value = value;
                s.sampled = sampled ? 1 : 0;
                memcpy(s.com, b.com, sizeof s.com);
                memcpy(s.ori, b.ori, sizeof s.ori);
                memcpy(s.vel, b.vel, sizeof s.vel);
                f->bs.push_back(s);
                if (!sampled) ++f->sources.wire_body_samples;
            }
        }
        // game state
        if (const StreamView* sv = dc.Find(kStreamGameState); sv && sv->records) {
            const size_t rec = sizeof(GameStateRecordDisk);
            if (sv->bytes % rec == 0) {
                for (size_t k = 0; k < sv->bytes / rec; ++k) {
                    GameStateRecordDisk g;
                    memcpy(&g, sv->records + k * rec, rec);
                    ErvState s{};
                    s.t = T(g.captureTimeUs);
                    s.phase = g.phase;
                    s.round = g.roundCounter;
                    s.blue_points = g.bluePoints;
                    s.orange_points = g.redPoints;
                    s.disc_owner = g.frisbeeOwnerId;
                    s.game_timer = g.gameTimer;
                    s.countdown = g.countdownTimer;
                    f->states.push_back(s);
                }
            }
        }
        // the live per-player block: ping, packet loss and the scoreboard numbers
        if (const StreamView* sv = dc.Find(kStreamPlayerStats); sv && sv->records) {
            const size_t rec = sizeof(PlayerStatsRecordDisk);
            if (sv->bytes % rec == 0) {
                for (size_t k = 0; k < sv->bytes / rec; ++k) {
                    PlayerStatsRecordDisk d;
                    memcpy(&d, sv->records + k * rec, rec);
                    ErvPlayerStats o{};
                    o.t = T(d.captureTimeUs);
                    o.platform_id = d.xplatformId;
                    o.slot = 0xFFFFFFFFu;
                    o.user_index = d.userIndex;
                    o.possession_time = d.possessionTime;
                    o.points = d.points, o.goals = d.goals, o.stuns = d.stuns, o.blocks = d.blocks;
                    o.assists = d.assists, o.saves = d.saves, o.interceptions = d.interceptions;
                    o.steals = d.steals, o.catches = d.catches, o.passes = d.passes, o.shots_taken = d.shotsTaken;
                    o.ping = d.ping, o.packet_loss = d.packetLossRatio;
                    o.emote = d.isEmotePlaying == kPlayerStatEmoteNone ? -1 : d.isEmotePlaying;
                    f->stats.push_back(o);
                }
            }
        }
        // events: stuns and goals
        for (int k = 0; k < 3; ++k) {
            const uint16_t here = identity::TapIndexForName(dc, tapNames[k], strlen(tapNames[k]), keyblob, sizeof keyblob);
            if (here != capture::kTapTypeIndexNone) tapIndex[k] = here;
        }
        if (const StreamView* sv = Usable(dc, kStreamEvent)) {
            bitio::BitReader br = ReaderOf(*sv);
            capture::EventDecoder dec;
            struct Row { uint64_t stamp; uint16_t type; std::vector<uint8_t> b; };
            std::vector<Row> rows;
            for (uint32_t n = 0; n < sv->recordCount; ++n) {
                capture::EventMessage em{};
                if (!dec.Decode(br, em, body, sizeof body)) break;
                if (em.typeIndex == tapIndex[2]) {   // a lobby entrant's state: who they are (names come from here)
                    replay::events::EntrantState es{};
                    if (replay::events::DecodeEntrantState(em.body, em.bodyBytes, &es) && es.displayName.n) {
                        ErvFile::Entrant en{};
                        en.platformCode = es.platformCode, en.accountId = es.accountId;
                        en.entrant = es.entrantIndex, en.generation = es.generation, en.team = es.team;
                        en.name.assign(es.displayName.p, es.displayName.n);
                        en.plat.assign(es.platformStr.p, es.platformStr.n);
                        en.t = T(em.stampUs);
                        f->entrants.push_back(std::move(en));
                    }
                    continue;
                }
                if (em.typeIndex != tapIndex[0] && em.typeIndex != tapIndex[1]) continue;
                rows.push_back({em.stampUs, em.typeIndex, std::vector<uint8_t>(em.body, em.body + em.bodyBytes)});
            }
            if (!rows.empty()) {
                uint64_t first = rows[0].stamp, last = rows[0].stamp;
                for (const Row& e : rows) first = std::min(first, e.stamp), last = std::max(last, e.stamp);
                for (const Row& e : rows) {
                    ErvEvent ev{};
                    ev.t = T(PlaceEvent(e.stamp, first, last, key.tBeginUs, key.tEndUs));
                    const uint8_t* p = e.b.data();
                    const uint32_t nb = uint32_t(e.b.size());
                    if (e.type == tapIndex[0] && nb >= sf::kBodyBytes) {
                        ev.kind = ERV_EVENT_STUN;
                        ev.a = Load<uint32_t>(p, sf::kOffVictim);
                        ev.b = Load<uint32_t>(p, sf::kOffPuncher);
                        ev.f0 = Load<float>(p, sf::kOffDuration);
                    } else if (e.type == tapIndex[1] && nb >= gf::kBodyBytes) {
                        ev.kind = ERV_EVENT_GOAL;
                        ev.team = Load<uint16_t>(p, gf::kOffTeam);
                        ev.points = Load<uint16_t>(p, gf::kOffPoints);
                        ev.a = Load<uint32_t>(p, gf::kOffScorer);
                        ev.b = Load<uint32_t>(p, gf::kOffAssist);
                        ev.f0 = Load<float>(p, gf::kOffSpeed);
                        ev.f1 = Load<float>(p, gf::kOffDistance);
                        ev.goal_type = Load<uint16_t>(p, gf::kOffGoalType);
                    } else {
                        continue;
                    }
                    f->events.push_back(ev);
                }
            }
        }
    }
    for (size_t i = 0; i < f->voices.size(); ++i) f->voices[i].payload = f->voiceBytes[i].data();

    // v2 players: one per (entrant, generation) the lobby rows name, with the last team they played on.
    // ReadRoster's per-entrant list merged everyone who ever held a number; it is replaced here.
    {
        std::vector<ErvPlayer> byId;
        // A row last seen far outside this file is a leftover of the session before it (joining a lobby
        // from a match keeps the match's roster in the first keyframes, on teams 0 / 1): not a player here.
        const double kStaleS = 60.0;
        auto stale = [&](const ErvFile::RawRow& rr) {
            if (!rr.last) return false;
            const double t = T(rr.last);
            return t < -kStaleS || t > f->info.duration_s + kStaleS;
        };
        for (const ErvFile::RawRow& rr : f->rosterRaw) {
            if (!rr.name[0] || stale(rr)) continue;
            const uint32_t id = uint32_t(rr.entrant) | (uint32_t(rr.generation) << 16);
            ErvPlayer* hit = nullptr;
            for (ErvPlayer& p : byId)
                if (p.slot == id) hit = &p;
            if (!hit) {
                byId.push_back(ErvPlayer{});
                hit = &byId.back();
                hit->slot = id;
                hit->team = 0xFFFF;
            }
            memcpy(hit->name, rr.name, sizeof hit->name);
            const bool playing = rr.active && (rr.team == 0 || rr.team == 1);
            if (playing || (hit->team != 0 && hit->team != 1)) hit->team = rr.team;
        }
        // manifest rows (already keyed by id) fill in anyone the keyframes never named
        for (const ErvPlayer& m : f->players) {
            bool have = false;
            for (const ErvPlayer& p : byId) have |= p.slot == m.slot;
            if (!have && m.name[0] && (m.slot >> 16) != 0) byId.push_back(m);
        }
        // the game's own entrant messages name an id better than the recorder's table does
        for (const auto& [id, e] : LatestEntrants(*f))
            for (ErvPlayer& p : byId)
                if (p.slot == id) Copy(p.name, sizeof p.name, e->name.c_str(), e->name.size());
        if (!byId.empty()) f->players = std::move(byId);
    }
    // A social lobby: everyone it names is on the game's social team (3) and nobody on blue / orange. The API's
    // teams are 0 blue, 1 orange, 2 neither (see erv_api.h), so the social team is reported as 2; and the
    // recorder, whom the roster does not name, is in the lobby with them.
    bool social = false, matchTeams = false;
    for (const ErvPlayer& p : f->players) social |= p.team == kTeamSocial, matchTeams |= p.team == 0 || p.team == 1;
    if (!(social && !matchTeams)) PlayersFromWire(*f);
    for (ErvPlayer& p : f->players)
        if (p.team == kTeamSocial) p.team = ERV_TEAM_OTHER;
    if (social && !matchTeams) f->players.push_back(ErvPlayer{ERV_SLOT_LOCAL, ERV_TEAM_OTHER, {}});
    for (const ErvFile::RawRow& rr : f->rosterRaw) {
        ErvRosterRow o{};
        o.t = T(rr.keyUs);
        o.first_seen = rr.first ? T(rr.first) : 0;
        o.last_seen = rr.last ? T(rr.last) : 0;
        o.platform_id = rr.platform;
        o.entrant = rr.entrant, o.generation = rr.generation, o.active = rr.active;
        o.team = rr.team == kTeamSocial ? ERV_TEAM_OTHER : rr.team;
        memcpy(o.name, rr.name, sizeof o.name);
        f->roster.push_back(o);
    }
    const bool noWire = !f->sources.wire_player_samples && !f->sources.wire_body_samples;
    if (!noWire) AccountsFromEntrants(*f);
    if (f->info.imported) {   // converted: the manifest says outright whose account each player is, and no one is the recorder
        for (size_t i = 0; i < m.playerCount; ++i)
            if (m.players[i].xplatformId)
                AddAccount(*f, m.players[i].xplatformId, uint32_t(m.players[i].userSlot) | (uint32_t(m.players[i].generation) << 16), {});
    } else if (const uint64_t me = RecorderAccount(*f)) {
        AddAccount(*f, me, ERV_SLOT_LOCAL, {});
    }
    auto byT = [](const auto& a, const auto& b) { return a.t < b.t; };
    {   // the samples and their extras in step
        std::vector<uint32_t> order(f->ps.size());
        for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return f->ps[a].t < f->ps[b].t; });
        std::vector<ErvPlayerSample> ps(order.size());
        std::vector<ErvPlayerExtra> extra(order.size());
        for (size_t i = 0; i < order.size(); ++i) ps[i] = f->ps[order[i]], extra[i] = f->extra[order[i]];
        f->ps.swap(ps), f->extra.swap(extra);
    }
    std::stable_sort(f->stats.begin(), f->stats.end(), byT);
    std::stable_sort(f->bs.begin(), f->bs.end(), byT);
    std::stable_sort(f->states.begin(), f->states.end(), byT);
    if (!noWire || !PlayersFromRoster(*f, m, double(begin))) {
        DropReusedLocalCopies(f->bs);
        SplitSharedComponents(f->bs);
    }
    ResolveStats(*f);
    std::stable_sort(f->events.begin(), f->events.end(), byT);
    // voices keep their recorded order (payload pointers index voiceBytes); sort a copy of the view
    std::stable_sort(f->voices.begin(), f->voices.end(), byT);

    f->info.player_count = uint32_t(f->players.size());
    f->info.player_sample_count = uint32_t(f->ps.size());
    f->info.body_sample_count = uint32_t(f->bs.size());
    f->info.state_count = uint32_t(f->states.size());
    f->info.event_count = uint32_t(f->events.size());
    f->info.voice_count = uint32_t(f->voices.size());
    return f;
}

void erv_close(ErvFile* f) { delete f; }

int erv_peek(const wchar_t* path, ErvInfo* out) {
    if (!out) return 0;
    *out = ErvInfo{};
    DemoReader r;
    if (!r.Open(path)) {
        g_err = r.RefusalReason() ? r.RefusalReason() : "cannot open";
        return 0;
    }
    const Manifest& m = r.GetManifest();
    out->level_id = m.levelId;
    out->gametype_id = m.gametypeId;
    out->t0_us = m.t0Us;
    out->player_count = m.playerCount;
    out->imported = (r.FileFlags() & kFlagImported) ? 1 : 0;
    out->recovered = r.WasRecovered() ? 1 : 0;
    uint64_t begin = UINT64_MAX, end = 0;
    for (size_t i = 0; i < r.ChapterCount(); ++i) {
        const ChapterKey k = r.ChapterAt(i);
        if (k.section == kSectionVoip) out->voice_count++;
        if (k.section != kSectionCore) continue;
        begin = std::min(begin, k.tBeginUs);
        end = std::max(end, k.tEndUs);
    }
    out->duration_s = begin == UINT64_MAX ? 0 : (end - begin) / 1e6;
    return 1;
}

const ErvInfo* erv_info(const ErvFile* f) { return f ? &f->info : nullptr; }
const ErvPlayer* erv_players(const ErvFile* f) { return f ? f->players.data() : nullptr; }
const ErvPlayerSample* erv_player_samples(const ErvFile* f) { return f ? f->ps.data() : nullptr; }
const ErvBodySample* erv_body_samples(const ErvFile* f) { return f ? f->bs.data() : nullptr; }
const ErvState* erv_states(const ErvFile* f) { return f ? f->states.data() : nullptr; }
const ErvEvent* erv_events(const ErvFile* f) { return f ? f->events.data() : nullptr; }
const ErvVoice* erv_voices(const ErvFile* f) { return f ? f->voices.data() : nullptr; }
const ErvRosterRow* erv_roster(const ErvFile* f, uint32_t* count) {
    if (count) *count = f ? uint32_t(f->roster.size()) : 0;
    return f ? f->roster.data() : nullptr;
}
const ErvAccount* erv_accounts(const ErvFile* f, uint32_t* count) {
    if (count) *count = f ? uint32_t(f->accounts.size()) : 0;
    return f ? f->accounts.data() : nullptr;
}
const ErvPlayerStats* erv_player_stats(const ErvFile* f, uint32_t* count) {
    if (count) *count = f ? uint32_t(f->stats.size()) : 0;
    return f ? f->stats.data() : nullptr;
}
const ErvPlayerExtra* erv_player_extra(const ErvFile* f) { return f ? f->extra.data() : nullptr; }
const ErvSources* erv_sources(const ErvFile* f) { return f ? &f->sources : nullptr; }

}  // extern "C"
