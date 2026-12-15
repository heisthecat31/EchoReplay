#include "bodymatch.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <random>

namespace erv_match {
namespace {

struct At { double t; float p[3], v[3], q[4]; };

struct Track {
    std::vector<At> k;
    std::vector<uint32_t> handle;     // per keyframe, kGone when the body is not there
    int before = -1;                  // the track this one probably carries on, cut at a jump
};
constexpr uint32_t kGone = 0xFFFFFFFFu;
constexpr float kSame = 0.35f;        // m: a body this near where the last one was heading is that one
constexpr double kGapS = 1.0;         // a handle unused this long is somebody new when it comes back

float Dist(const float* a, const float* b) {
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return std::sqrt(x * x + y * y + z * z);
}
// where `a` would be at `t`, carried on by its velocity
float Miss(const At& a, const At& b) {
    const float dt = float(b.t - a.t);
    const float p[3] = {a.p[0] + a.v[0] * dt, a.p[1] + a.v[1] * dt, a.p[2] + a.v[2] * dt};
    return std::min(Dist(p, b.p), Dist(a.p, b.p));
}

const At* Near(const std::vector<At>& k, double t, double within) {
    auto it = std::lower_bound(k.begin(), k.end(), t, [](const At& a, double v) { return a.t < v; });
    const At* best = nullptr;
    if (it != k.end()) best = &*it;
    if (it != k.begin() && (!best || t - (it - 1)->t < best->t - t)) best = &*(it - 1);
    return best && std::fabs(best->t - t) <= within ? best : nullptr;
}

float Yaw(const float* q) {
    // the heading of the rotated z axis
    const float x = 2 * (q[0] * q[2] + q[3] * q[1]), z = 1 - 2 * (q[0] * q[0] + q[1] * q[1]);
    return std::atan2(x, z);
}

}  // namespace

std::vector<int> Match(const Input& in) {
    const std::vector<ErvBodySample>& bs = *in.bodies;
    std::vector<int> out(bs.size(), -1);
    const size_t P = in.people.size(), K = in.keys.size();
    if (!P || !K) return out;

    // ---- tracks: one body each
    std::vector<Track> tracks;
    std::vector<int> trackOf(bs.size(), -1);
    {
        struct Cur { int track; At last; };
        std::map<uint64_t, Cur> cur;
        std::vector<double> shuffles;   // when the pool's rows were seen to come, go or move
        for (size_t i = 0; i < bs.size();) {
            // one tick: the pool rows sampled together
            size_t j = i;
            std::vector<size_t> rows;
            for (; j < bs.size() && bs[j].t - bs[i].t < 1e-4; ++j) {
                const ErvBodySample& b = bs[j];
                if (b.id_tag != ERV_TAG_LOCAL || (b.com[0] == 0 && b.com[1] == 0 && b.com[2] == 0)) continue;
                rows.push_back(j);
            }
            // Each row goes on with the body its handle had, except where another row's body is now plainly there (the
            // pool moved it): one row per body, the surest first.
            const size_t R = rows.size();
            std::vector<At> now(R);
            std::vector<int> got(R, -1);
            bool calm = true;
            for (size_t r = 0; r < R; ++r) {
                const ErvBodySample& b = bs[rows[r]];
                now[r] = {b.t, {b.com[0], b.com[1], b.com[2]}, {b.vel[0], b.vel[1], b.vel[2]}, {b.ori[0], b.ori[1], b.ori[2], b.ori[3]}};
                const auto own = cur.find(b.id_value);
                if (own == cur.end() || b.t - own->second.last.t >= kGapS) continue;
                if (Miss(own->second.last, now[r]) <= kSame) got[r] = own->second.track;
                else calm = false;
            }
            if (!calm) {
                std::vector<int> taken;
                for (int t : got)
                    if (t >= 0) taken.push_back(t);
                auto isTaken = [&](int t) { return std::find(taken.begin(), taken.end(), t) != taken.end(); };
                struct Pair { float d; size_t r; int track; };
                std::vector<Pair> pairs;
                for (size_t r = 0; r < R; ++r) {
                    if (got[r] >= 0) continue;
                    for (const auto& [h, c] : cur)
                        if (now[r].t - c.last.t < 0.25 && !isTaken(c.track))
                            if (const float d = Miss(c.last, now[r]); d <= kSame) pairs.push_back({d, r, c.track});
                }
                std::sort(pairs.begin(), pairs.end(), [](const Pair& x, const Pair& y) { return x.d < y.d; });
                std::map<int, int> left;   // a track taken -> the one its taker came from
                for (const Pair& q : pairs) {
                    if (got[q.r] >= 0 || isTaken(q.track)) continue;
                    got[q.r] = q.track, taken.push_back(q.track);
                    const auto own = cur.find(bs[rows[q.r]].id_value);
                    if (own != cur.end() && own->second.track == q.track) continue;
                    shuffles.push_back(now[q.r].t);
                    if (own != cur.end()) left[q.track] = own->second.track;
                }
                // the rest teleported (a round's reset): still the same handle's body, or if that one was taken,
                // the body its taker gave up
                for (size_t r = 0; r < R; ++r) {
                    const auto own = cur.find(bs[rows[r]].id_value);
                    if (got[r] >= 0 || own == cur.end() || now[r].t - own->second.last.t >= kGapS) continue;
                    int t = own->second.track;
                    for (int hop = 0; hop < 32 && isTaken(t) && left.count(t); ++hop) t = left[t];
                    if (isTaken(t)) continue;
                    taken.push_back(t);
                    got[r] = int(tracks.size()), tracks.push_back({});
                    tracks.back().before = t;
                }
            }
            for (size_t r = 0; r < R; ++r) {
                if (got[r] < 0) got[r] = int(tracks.size()), tracks.push_back({}), shuffles.push_back(now[r].t);
                // a handle whose body moved to another row has nobody's body until it is used again
                for (auto it = cur.begin(); it != cur.end();)
                    it = it->second.track == got[r] && it->first != bs[rows[r]].id_value ? cur.erase(it) : std::next(it);
                cur[bs[rows[r]].id_value] = {got[r], now[r]};
                trackOf[rows[r]] = got[r];
                tracks[size_t(got[r])].k.push_back(now[r]);
            }
            for (auto it = cur.begin(); it != cur.end();) {
                const bool gone = !rows.empty() && now[0].t - it->second.last.t > kGapS;
                if (gone) shuffles.push_back(it->second.last.t);
                it = gone ? cur.erase(it) : std::next(it);
            }
            i = std::max(j, i + 1);
        }
        // A jump is a round's reset, and the handles say who is who across it -- unless the pool was shuffled around
        // then. Those cuts stay, for the evidence to join.
        std::sort(shuffles.begin(), shuffles.end());
        std::vector<int> root(tracks.size());
        for (size_t t = 0; t < tracks.size(); ++t) {
            Track& tr = tracks[t];
            root[t] = int(t);
            if (tr.before < 0 || tr.k.empty()) continue;
            const double at = tr.k.front().t;
            const auto s = std::lower_bound(shuffles.begin(), shuffles.end(), at - 0.02);
            tr.before = root[size_t(tr.before)];
            if (s != shuffles.end() && *s <= at + 0.02) continue;
            root[t] = tr.before;
            Track& to = tracks[size_t(tr.before)];
            to.k.insert(to.k.end(), tr.k.begin(), tr.k.end());
            tr.k.clear(), tr.before = -1;
        }
        for (int& t : trackOf)
            if (t >= 0) t = root[size_t(t)];
    }
    std::vector<size_t> use;   // tracks long enough to be someone
    for (size_t i = 0; i < tracks.size(); ++i)
        if (tracks[i].k.size() >= 45) use.push_back(i);
    const size_t T = use.size();
    if (!T) return out;

    // ---- which handle each track sits on, per keyframe
    for (Track& t : tracks) t.handle.assign(K, kGone);
    {
        size_t k = 0;
        for (size_t i = 0; i < bs.size() && k < K; ++i) {
            while (k < K && in.keys[k] < bs[i].t - 0.25) ++k;
            if (k < K && std::fabs(in.keys[k] - bs[i].t) <= 0.25 && trackOf[i] >= 0)
                tracks[size_t(trackOf[i])].handle[k] = uint32_t(bs[i].id_value);
        }
    }

    // ---- what speaks for or against each (track, person), in "keyframes of evidence"
    std::vector<double> one(T * P, 0.0);
    std::vector<double> side(T, 0.0);   // > 0 orange, < 0 blue
    {
        const std::vector<ErvState>& st = *in.states;
        for (size_t s = 0; s < st.size(); ++s) {
            if (st[s].phase != 5 || (s && st[s - 1].phase == 5)) continue;   // RoundStart: in the launch tubes
            for (size_t a = 0; a < T; ++a)
                if (const At* p = Near(tracks[use[a]].k, st[s].t + 1.0, 0.3); p && std::fabs(p->p[2]) > 30) side[a] += p->p[2] > 0 ? 1 : -1;
        }
    }
    auto opponents = [&](size_t a, size_t b) { return side[a] * side[b] < 0; };
    for (size_t a = 0; a < T; ++a) {
        const Track& tr = tracks[use[a]];
        for (size_t p = 0; p < P; ++p) {
            const Person& who = in.people[p];
            double c = 0;
            for (size_t k = 0; k < K; ++k) {
                const bool body = tr.handle[k] != kGone;
                if (body && !who.here[k]) c += 1.0;
            }
            if (side[a] != 0 && (side[a] > 0) != (who.team == 1)) c += 12.0 * std::min(3.0, std::fabs(side[a]));
            one[a * P + p] = c;
        }
    }
    // counts: how near an opponent (or, for a save, a goal) this body came just before one went up, against its
    // own team's best: the right person is usually the nearest, so the others pay for being further
    const double kWeight[] = {2.5, 1.5, 0.6, 1.5};
    for (size_t p = 0; p < P; ++p) {
        for (const Person::Mark& mark : in.people[p].marks) {
            std::vector<float> reach(T, -1.f);
            float lowest = 1e9f;
            for (size_t a = 0; a < T; ++a) {
                if (side[a] != 0 && (side[a] > 0) != (in.people[p].team == 1)) continue;
                for (double t = mark.t - 2.4; t <= mark.t + 0.3; t += 0.045) {
                    const At* me = Near(tracks[use[a]].k, t, 0.05);
                    if (!me) continue;
                    auto keep = [&](const float* at) {
                        const float d = Dist(me->p, at);
                        if (reach[a] < 0 || d < reach[a]) reach[a] = d;
                    };
                    if (mark.kind == kSave) {
                        for (float z : {-36.f, 36.f}) {
                            const float goal[3] = {0, 0, z};
                            keep(goal);
                        }
                        continue;
                    }
                    for (size_t b = 0; b < T; ++b)
                        if (b != a && opponents(a, b))
                            if (const At* o = Near(tracks[use[b]].k, t, 0.05)) keep(o->p);
                }
                if (reach[a] >= 0) lowest = std::min(lowest, reach[a]);
            }
            const float span = mark.kind == kSave ? 8.f : 2.f;
            for (size_t a = 0; a < T; ++a)
                if (reach[a] >= 0) one[a * P + p] += kWeight[mark.kind] * std::clamp((reach[a] - std::max(lowest, mark.kind == kSave ? 2.f : 0.5f)) / span, 0.f, 1.f);
        }
    }
    // the recorder: their pose's heading against each body's
    for (size_t p = 0; p < P; ++p) {
        if (!in.people[p].recorder) continue;
        std::vector<double> off(T, 0);
        std::vector<int> n(T, 0);
        double last = -1;
        for (const ErvPlayerSample& s : *in.poses) {
            if (!s.sampled || s.t - last < 0.5) continue;
            last = s.t;
            for (size_t a = 0; a < T; ++a) {
                const At* b = Near(tracks[use[a]].k, s.t, 0.03);
                if (!b) continue;
                const float d = std::fabs(std::remainder(Yaw(b->q) - Yaw(s.head_q), 6.2831853f));
                off[a] += std::min(d, 1.5f), ++n[a];
            }
        }
        for (size_t a = 0; a < T; ++a) one[a * P + p] += n[a] ? 60.0 * off[a] / n[a] : 0.0;
    }

    // ---- pairs: one person cannot be two bodies at once; the pool keeps the user table's order
    std::vector<double> clash(T * T, 0.0);
    std::vector<float> order(T * T * P * P, 0.f);
    for (size_t k = 0; k < K; ++k)
        for (size_t a = 0; a < T; ++a) {
            const uint32_t ha = tracks[use[a]].handle[k];
            if (ha == kGone) continue;
            for (size_t b = 0; b < T; ++b) {
                const uint32_t hb = tracks[use[b]].handle[k];
                if (hb == kGone || a == b) continue;
                clash[a * T + b] += 1.0;
                if (ha > hb) continue;
                for (size_t p = 0; p < P; ++p)
                    for (size_t q = 0; q < P; ++q)
                        if (p != q && in.people[p].here[k] && in.people[q].here[k] && in.people[p].index[k] > in.people[q].index[k])
                            order[((a * T + b) * P + p) * P + q] += 0.005f;
            }
        }

    const double kNobody = 0.8;   // per keyframe, for leaving a body unexplained
    auto together = [&](size_t a, int p, size_t b, int q) {
        if (p < 0 || q < 0) return 0.0;
        if (p == q) return 3.0 * clash[a * T + b];
        return double(order[((a * T + b) * P + size_t(p)) * P + size_t(q)] + order[((b * T + a) * P + size_t(q)) * P + size_t(p)]);
    };
    auto carries = [&](size_t a, size_t b) { return tracks[use[b]].before == int(use[a]) || tracks[use[a]].before == int(use[b]); };
    std::vector<uint8_t> linked(T * T, 0);
    for (size_t a = 0; a < T; ++a)
        for (size_t b = 0; b < T; ++b) linked[a * T + b] = carries(a, b);
    const double kCut = 1.0;   // for calling the two sides of a cut two people
    auto pairCost = [&](size_t a, int p, size_t b, int q) {
        if (linked[a * T + b] && p != q) return kCut + together(a, p, b, q);
        return together(a, p, b, q);
    };
    std::vector<double> none(T, 0.0);
    for (size_t a = 0; a < T; ++a)
        for (size_t k = 0; k < K; ++k)
            if (tracks[use[a]].handle[k] != kGone) none[a] += kNobody;
    auto single = [&](size_t a, int p) { return p < 0 ? none[a] : one[a * P + size_t(p)]; };
    auto total = [&](const std::vector<int>& x) {
        double c = 0;
        for (size_t a = 0; a < T; ++a) {
            c += single(a, x[a]);
            for (size_t b = a + 1; b < T; ++b) c += pairCost(a, x[a], b, x[b]);
        }
        return c;
    };

    // hill climbing over moves and swaps, from many starts; the numbers are small (about ten by ten)
    std::mt19937 rng(1);
    std::vector<int> best(T, -1);
    double bestCost = total(best);
    for (int start = 0; start < 60; ++start) {
        std::vector<int> x(T);
        for (int& v : x) v = int(rng() % P);
        double c = total(x);
        for (bool better = true; better;) {
            better = false;
            for (size_t a = 0; a < T; ++a) {
                const int was = x[a];
                for (int p = -1; p < int(P); ++p) {
                    if (p == x[a]) continue;
                    const int keep = x[a];
                    x[a] = p;
                    const double n = total(x);
                    if (n < c - 1e-9) c = n, better = true;
                    else x[a] = keep;
                }
                (void)was;
                for (size_t b = a + 1; b < T; ++b) {
                    if (x[a] == x[b]) continue;
                    std::swap(x[a], x[b]);
                    const double n = total(x);
                    if (n < c - 1e-9) c = n, better = true;
                    else std::swap(x[a], x[b]);
                }
            }
        }
        if (c < bestCost) bestCost = c, best = x;
    }

    std::vector<int> personOf(tracks.size(), -1);
    for (size_t a = 0; a < T; ++a) personOf[use[a]] = best[a];
    for (size_t i = 0; i < bs.size(); ++i)
        if (trackOf[i] >= 0) out[i] = personOf[size_t(trackOf[i])];
    return out;
}

}  // namespace erv_match
