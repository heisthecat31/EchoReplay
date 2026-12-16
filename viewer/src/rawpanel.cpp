#include "rawpanel.h"

#include <imgui.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>

namespace erv {
namespace {

const ImVec4 kDim{0.55f, 0.58f, 0.64f, 1.f}, kWarn{1.f, 0.8f, 0.3f, 1.f};
ImVec4 TeamColor(uint32_t team) {
    return team == 0 ? ImVec4{0.25f, 0.62f, 1.f, 1.f} : team == 1 ? ImVec4{1.f, 0.58f, 0.16f, 1.f} : ImVec4{0.75f, 0.78f, 0.82f, 1.f};
}

std::string F(const char* fmt, ...) {
    char b[256];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    return b;
}
std::string Vec(V3 v) { return F("%8.3f %8.3f %8.3f", v.x, v.y, v.z); }
std::string Quat(Q4 q) { return F("%6.3f %6.3f %6.3f %6.3f", q.x, q.y, q.z, q.w); }
std::string Count(int32_t v) { return v < 0 ? "-" : std::to_string(v); }
std::string Hold(uint32_t slot, uint32_t gen) { return (slot & 0xFFFF) == 0xFFFF ? "nothing" : F("slot %u (gen %u)", slot & 0xFFFF, gen); }

template <class K>
const K* Latest(const std::vector<K>& v, double t, double within) {
    auto it = std::upper_bound(v.begin(), v.end(), t, [](double x, const K& k) { return x < k.t; });
    return it == v.begin() || t - (it - 1)->t > within ? nullptr : &*(it - 1);
}

// A recording's own velocity. The old formats' converted copies have none, only the head's step from frame to frame,
// which jumps with every nod: theirs is how far it got over the 0.2 s around now.
V3 Velocity(const Part& part, const std::vector<BodyKey>& v, double t, const BodyKey& now) {
    if (!part.imported) return now.vel;
    const BodyKey *a = Latest(v, t - 0.1, 0.1), *b = Latest(v, t + 0.1, 0.1);
    if (!a) a = &now;
    if (!b) b = &now;
    if (b->t - a->t < 0.05 || Len(b->com - a->com) > 8) return now.vel;   // (a respawn)
    return (b->com - a->com) * float(1 / (b->t - a->t));
}

const char* Phase(uint32_t p) {
    static const char* const k[] = {"not sampled", "no game mode", "unknown", "team room wait", "pre match", "round start", "playing",
                                    "score", "round over", "post match", "pre sudden death", "sudden death", "post sudden death"};
    return p < 13 ? k[p] : "?";
}

struct Rows {   // a two column name / value table
    ImFont* mono;
    bool open;
    Rows(const char* id, ImFont* f, float scale) : mono(f) {
        open = ImGui::BeginTable(id, 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit);
        if (open) ImGui::TableSetupColumn("k", 0, 170 * scale), ImGui::TableSetupColumn("v", ImGuiTableColumnFlags_WidthStretch);
    }
    ~Rows() { if (open) ImGui::EndTable(); }
    void operator()(const char* k, const std::string& v) {
        if (!open) return;
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextColored(kDim, "%s", k);
        ImGui::TableNextColumn();
        ImGui::PushFont(mono);
        if (v.empty()) ImGui::TextColored(kDim, "-");
        else ImGui::TextUnformatted(v.c_str());
        ImGui::PopFont();
    }
};

const Person* PersonOf(const Part& part, const PlayerTrack& p) { return p.person >= 0 ? &part.people[size_t(p.person)] : nullptr; }

void Everyone(const Part& part, double t, int& focus, float s, ImFont* mono) {
    const int kCols = 22;
    if (!ImGui::BeginTable("everyone", kCols, ImGuiTableFlags_RowBg | ImGuiTableFlags_Borders | ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY |
                                                  ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_Resizable)) return;
    for (const char* h : {"Player", "Ping", "Loss", "Speed", "Head (x y z)", "Left hand", "Right hand", "Trig L", "Trig R", "Possession", "Pts", "Goals",
                          "Assists", "Saves", "Stuns", "Blocks", "Steals", "Intercepts", "Catches", "Passes", "Shots", "Emote"})
        ImGui::TableSetupColumn(h);
    ImGui::TableSetupScrollFreeze(1, 1);
    ImGui::TableHeadersRow();
    auto cell = [&](const std::string& v) {
        ImGui::TableNextColumn();
        ImGui::PushFont(mono);
        if (v.empty() || v == "-") ImGui::TextColored(kDim, "-");
        else ImGui::TextUnformatted(v.c_str());
        ImGui::PopFont();
    };
    auto row = [&](const std::string& name, uint32_t team, int track, const Person* who) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::PushID(track >= 0 ? track : 1000 + int(who - part.people.data()));
        ImGui::PushStyleColor(ImGuiCol_Text, TeamColor(team));
        if (ImGui::Selectable(name.c_str(), track >= 0 && focus == track, ImGuiSelectableFlags_SpanAllColumns) && track >= 0) focus = track;
        ImGui::PopStyleColor();
        ImGui::PopID();
        const ErvPlayerStats* st = who ? StatsAt(*who, t) : nullptr;
        const PlayerTrack* p = track >= 0 ? &part.players[size_t(track)] : nullptr;
        const BodyKey* b = p ? Latest(p->body, t, 1.0) : nullptr;
        const PoseKey* k = p ? Latest(p->pose, t, 1.0) : nullptr;
        cell(st && st->ping >= 0 ? F("%d ms", st->ping) : "");
        cell(st && st->packet_loss >= 0 ? F("%.2f%%", st->packet_loss * 100) : "");
        cell(b ? F("%5.2f", Len(Velocity(part, p->body, t, *b))) : "");
        cell(b ? Vec(b->com) : "");
        cell(b && k ? Vec(b->com + k->l_off) : "");
        cell(b && k ? Vec(b->com + k->r_off) : "");
        cell(k ? F("%.2f", k->trig_l) : "");
        cell(k ? F("%.2f", k->trig_r) : "");
        cell(st && st->possession_time >= 0 ? F("%.1f s", st->possession_time) : "");
        for (int32_t v : {st ? st->points : -1, st ? st->goals : -1, st ? st->assists : -1, st ? st->saves : -1, st ? st->stuns : -1, st ? st->blocks : -1,
                          st ? st->steals : -1, st ? st->interceptions : -1, st ? st->catches : -1, st ? st->passes : -1, st ? st->shots_taken : -1})
            cell(Count(v));
        cell(st ? (st->emote == 1 ? "yes" : st->emote == 0 ? "no" : "-") : "");
    };
    for (uint32_t team : {0u, 1u, 2u, 0xFFFFu})
        for (size_t i = 0; i < part.players.size(); ++i) {
            const PlayerTrack& p = part.players[i];
            if (p.team != team || t < p.first - 0.5 || t > p.last + 0.5) continue;
            row(p.name, p.team, int(i), PersonOf(part, p));
        }
    for (const Person& p : part.people)   // spectators and the like: no body, still in the match's list
        if (p.track < 0 && !p.stats.empty() && t >= p.stats.front().t && t <= p.stats.back().t + 6) row(p.name + "  (no body)", 2, -1, &p);
    ImGui::EndTable();
}

void One(const Part& part, double t, int& focus, float s, ImFont* mono) {
    if (part.players.empty()) return ImGui::TextDisabled("No players in this part.");
    static int last = 0;
    if (focus >= 0) last = focus;
    last = std::clamp(last, 0, int(part.players.size()) - 1);
    ImGui::SetNextItemWidth(260 * s);
    if (ImGui::BeginCombo("##who", part.players[size_t(last)].name.c_str())) {
        for (size_t i = 0; i < part.players.size(); ++i) {
            ImGui::PushID(int(i));
            if (ImGui::Selectable(part.players[i].name.c_str(), int(i) == last)) {
                last = int(i);
                if (focus >= 0) focus = last;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    const PlayerTrack& p = part.players[size_t(last)];
    const Person* who = PersonOf(part, p);
    if (p.body_guess) ImGui::TextColored(kWarn, "Which body is theirs was worked out: this recording does not say.");
    if (p.pose.empty()) ImGui::TextColored(kWarn, "Their hands are not in this recording. The ones drawn are a resting pose.");
    ImGui::BeginChild("one");
    {
        Rows r("who", mono, s);
        r("Account id", p.account ? F("%016llX", (unsigned long long)p.account) : "");
        r("User slot", p.slot == ERV_SLOT_LOCAL ? "local player (the recorder)" : (p.slot & 0xFFFF) >= 0x100 && p.account ? "not recorded" : F("%u  generation %u", p.slot & 0xFFFF, p.slot >> 16));
        r("Team", p.team == 0 ? "0  blue" : p.team == 1 ? "1  orange" : p.team == 2 ? "2  spectator / none" : "");
        r("Name from", p.recorder && !(who && who->from_book) ? "the viewer" : who && who->recorded_name ? "this recording" : who && who->from_book ? "another recording on this PC" : "not known");
        r("In the recording", F("%.2f to %.2f s", p.first, p.last));
    }
    ImGui::SeparatorText("Live stats");
    {
        const ErvPlayerStats* st = who ? StatsAt(*who, t) : nullptr;
        Rows r("stats", mono, s);
        r("Ping", st && st->ping >= 0 ? F("%d ms", st->ping) : "");
        r("Packet loss", st && st->packet_loss >= 0 ? F("%.6f  (%.2f%%)", st->packet_loss, st->packet_loss * 100) : "");
        r("Possession time", st && st->possession_time >= 0 ? F("%.3f s", st->possession_time) : "");
        if (st) {
            r("Points / goals", Count(st->points) + " / " + Count(st->goals));
            r("Assists / saves", Count(st->assists) + " / " + Count(st->saves));
            r("Stuns / blocks", Count(st->stuns) + " / " + Count(st->blocks));
            r("Steals / interceptions", Count(st->steals) + " / " + Count(st->interceptions));
            r("Catches / passes", Count(st->catches) + " / " + Count(st->passes));
            r("Shots taken", Count(st->shots_taken));
            r("Emote playing", st->emote < 0 ? "" : st->emote ? "yes" : "no");
            r("User index", F("%u", st->user_index));
            r("Last change", F("%.3f s", st->t));
        }
    }
    ImGui::SeparatorText("Head and body");
    const BodyKey* b = Latest(p.body, t, 1.0);
    {
        Rows r("body", mono, s);
        r("Head position", b ? Vec(b->com) : "");
        r("Head orientation", b ? Quat(b->ori) : "");
        const V3 vel = b ? Velocity(part, p.body, t, *b) : V3{};
        r("Velocity", b ? Vec(vel) + F("  = %.2f m/s", Len(vel)) : "");
        r("Sampled at", b ? F("%.3f s", b->t) : "");
        r("Samples", std::to_string(p.body.size()));
    }
    ImGui::SeparatorText("Hands and pose");
    if (p.pose.empty()) ImGui::TextDisabled("not recorded");
    else if (const PoseKey* k = Latest(p.pose, t, 1.0)) {
        Rows r("pose", mono, s);
        r("Left hand position", b ? Vec(b->com + k->l_off) : "");
        r("Left hand from head", Vec(k->l_off));
        r("Left hand orientation", Quat(k->l_q));
        r("Right hand position", b ? Vec(b->com + k->r_off) : "");
        r("Right hand from head", Vec(k->r_off));
        r("Right hand orientation", Quat(k->r_q));
        r("Body orientation", Quat(k->head_q));
        r("Triggers (L R)", F("%.3f  %.3f", k->trig_l, k->trig_r));
        r("Left hand holds", Hold(k->hold_l, k->extra.hold_l_gen));
        r("Right hand holds", Hold(k->hold_r, k->extra.hold_r_gen));
        r("Reference velocity", Vec({k->extra.ref_vel[0], k->extra.ref_vel[1], k->extra.ref_vel[2]}));
        r("Bend back / forward", F("%.3f / %.3f", k->extra.bend_back, k->extra.bend_fwd));
        r("Rest height", F("%.3f", k->extra.rest_height));
        r("Anchor", F("%08X", k->extra.anchor));
        r("State bits", F("%07X", k->bits));
        r("Source", k->sampled ? "the recorder's own game, every frame" : "network record");
        r("Sampled at", F("%.3f s", k->t));
        r("Samples", std::to_string(p.pose.size()));
    } else {
        ImGui::TextDisabled("none at this moment");
    }
    ImGui::SeparatorText("Voice");
    {
        Rows r("voice", mono, s);
        r("Frames", std::to_string(p.voice.size()));
        const auto v = std::upper_bound(p.voice.begin(), p.voice.end(), t);
        r("Last frame", v == p.voice.begin() ? "" : F("%.3f s", *(v - 1)));
    }
    ImGui::EndChild();
}

void Match(const Part& part, double t, float s, ImFont* mono) {
    const State* st = StateAt(part, t);
    ImGui::SeparatorText("Game state");
    {
        Rows r("state", mono, s);
        r("Phase", st ? F("%u  %s", st->phase, Phase(st->phase)) : "");
        r("Round", st ? F("%u", st->round) : "");
        r("Blue / orange points", st ? F("%u / %u", st->blue, st->orange) : "");
        r("Game clock", st ? F("%.3f s", st->clock) : "");
        r("Countdown", st ? F("%.3f s", st->countdown) : "");
        r("Disc owner", st ? ((st->disc_owner & 0xFFFF) == 0xFFFF ? "nobody" : F("%08X", st->disc_owner)) : "");
        r("Sampled at", st ? F("%.3f s", st->t) : "");
    }
    ImGui::SeparatorText(part.discs.size() > 1 ? "Discs" : "Disc");
    bool any = false;
    for (size_t i = 0; i < part.discs.size(); ++i) {
        const BodyKey* d = Latest(part.discs[i], t, 2.0);
        if (!d) continue;
        any = true;
        ImGui::PushID(int(i));
        Rows r("disc", mono, s);
        r("Position", Vec(d->com));
        r("Orientation", Quat(d->ori));
        const V3 vel = Velocity(part, part.disc, t, *d);
        r("Velocity", Vec(vel) + F("  = %.2f m/s", Len(vel)));
        r("Sampled at", F("%.3f s", d->t));
        ImGui::PopID();
    }
    if (!any) ImGui::TextDisabled(part.discs.empty() ? "not recorded" : "not in play");
    ImGui::SeparatorText("Events so far");
    if (part.events.empty()) ImGui::TextDisabled(part.NoNetwork() ? "goals and stuns are not recorded as events here; see the counts" : "none");
    ImGui::BeginChild("events");
    ImGui::PushFont(mono);
    auto name = [&](int i) { return i >= 0 && size_t(i) < part.players.size() ? part.players[size_t(i)].name : std::string("?"); };
    for (auto e = part.events.rbegin(); e != part.events.rend(); ++e) {
        if (e->t > t) continue;
        if (e->kind == ERV_EVENT_GOAL) ImGui::Text("%9.3f  goal  %s  assist %s  %u pts  %.1f m/s  %.1f m  type %u", e->t, name(e->a).c_str(), name(e->b).c_str(), e->points, e->f0, e->f1, e->goal_type);
        else if (e->kind == ERV_EVENT_STUN) ImGui::Text("%9.3f  stun  %s  by %s  %.2f s", e->t, name(e->a).c_str(), name(e->b).c_str(), e->f0);
        else ImGui::Text("%9.3f  stat  %s  %s", e->t, name(e->a).c_str(), name(e->b).c_str());
    }
    ImGui::PopFont();
    ImGui::EndChild();
}

void File(const Part& part, float s, ImFont* mono) {
    Rows r("file", mono, s);
    r("Map", F("%016llX  %s", (unsigned long long)part.level_id, part.level_name.c_str()));
    r("Game type", F("%016llX", (unsigned long long)part.gametype_id));
    r("Length", F("%.3f s", part.duration));
    r("Network taps live", part.sources.taps_total ? F("%u of %u", part.sources.taps_live, part.sources.taps_total) : "");
    r("Network pose records", std::to_string(part.sources.wire_player_samples));
    r("Network body records", std::to_string(part.sources.wire_body_samples));
    r("Pose samples", std::to_string(part.info.player_sample_count));
    r("Body samples", std::to_string(part.info.body_sample_count));
    r("Game state samples", std::to_string(part.info.state_count));
    r("Events", std::to_string(part.info.event_count));
    r("Voice frames", std::to_string(part.info.voice_count));
    r("People", std::to_string(part.people.size()));
    r("Imported from old format", part.imported ? "yes" : "no");
    r("Recovered (cut short)", part.info.recovered ? "yes" : "no");
}

}  // namespace

void RawPanel(const Part& part, double t, int& focus, bool* open, float s, ImFont* mono) {
    // between the players and view panels
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos({325 * s, 70 * s}, ImGuiCond_Appearing);
    ImGui::SetNextWindowSize({std::clamp(screen.x - 620 * s, 360 * s, 900 * s), std::clamp(screen.y * 0.45f, 200 * s, 460 * s)}, ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints({360 * s, 200 * s}, {4000 * s, 4000 * s});
    if (ImGui::Begin("Raw API", open)) {
        if (part.NoNetwork())
            ImGui::TextColored(kWarn, "Recorded without network data: no names, disc, goals, stuns or other players' hands in the file.");
        if (ImGui::BeginTabBar("raw")) {
            if (ImGui::BeginTabItem("Everyone")) Everyone(part, t, focus, s, mono), ImGui::EndTabItem();
            if (ImGui::BeginTabItem("Player")) One(part, t, focus, s, mono), ImGui::EndTabItem();
            if (ImGui::BeginTabItem("Match")) Match(part, t, s, mono), ImGui::EndTabItem();
            if (ImGui::BeginTabItem("File")) File(part, s, mono), ImGui::EndTabItem();
            ImGui::EndTabBar();
        }
    }
    ImGui::End();
}

}  // namespace erv
