#include "namebook.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace fs = std::filesystem;

namespace erv::namebook {
namespace {

struct Known {
    std::string name;
    double date = 0;      // of the recording it came from: people rename, the newest wins
};

std::mutex m;             // everything below
std::map<uint64_t, Known> names;
std::map<uint64_t, int> recorders;      // account -> recordings it made
std::set<std::string> read;             // file names already read
std::set<uint64_t> wanted;
std::vector<fs::path> folders;
fs::path store;
uint32_t version = 0;

std::thread worker;
std::atomic<bool> stop{false};
std::atomic<int> done{0}, total{0};

std::string U8(const std::wstring& w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    return s;
}

// "2026-12-13_23-53-24_..." -> 20261213235324; 0 for another kind of name
double DateOf(const fs::path& p) {
    std::string d;
    for (char c : U8(p.filename().wstring()).substr(0, 19))
        if (c >= '0' && c <= '9') d += c;
    return d.size() == 14 ? atof(d.c_str()) : 0;
}

void Learn(uint64_t account, const std::string& name, double date) {   // m held
    Known& k = names[account];
    if (name.empty() || (!k.name.empty() && date < k.date)) return;
    if (k.name != name) ++version;
    k.name = name, k.date = date;
    wanted.erase(account);
}

void Save() {   // m held
    std::ofstream f(store, std::ios::binary | std::ios::trunc);
    for (auto& [id, k] : names) {
        if (k.name.empty()) continue;
        char b[64];
        snprintf(b, sizeof b, "name\t%016llx\t%.0f\t", (unsigned long long)id, k.date);
        std::string n = k.name;
        for (char& c : n)
            if (c == '\t' || c == '\n' || c == '\r') c = ' ';
        f << b << n << "\n";
    }
    for (auto& [id, n] : recorders) {
        char b[64];
        snprintf(b, sizeof b, "recorder\t%016llx\t%d\n", (unsigned long long)id, n);
        f << b;
    }
    for (const std::string& r : read) f << "read\t" << r << "\n";
}

void Load() {
    std::ifstream f(store, std::ios::binary);
    std::string line;
    while (std::getline(f, line)) {
        std::vector<std::string> c(1);
        for (char ch : line) {
            if (ch == '\t' && c.size() < 4) c.emplace_back();
            else c.back() += ch;
        }
        if (c[0] == "name" && c.size() == 4) names[strtoull(c[1].c_str(), nullptr, 16)] = {c[3], atof(c[2].c_str())};
        else if (c[0] == "recorder" && c.size() == 3) recorders[strtoull(c[1].c_str(), nullptr, 16)] = atoi(c[2].c_str());
        else if (c[0] == "read" && c.size() == 2) read.insert(c[1]);
    }
}

void Work(const std::vector<fs::path>& files, std::atomic<size_t>& next) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);   // behind the replay being watched
    for (size_t i; (i = next++) < files.size();) {
        const fs::path& p = files[i];
        {
            std::lock_guard<std::mutex> l(m);
            if (stop || wanted.empty()) break;
        }
        const double date = DateOf(p);
        ErvFile* f = erv_open(p.c_str());
        {
            std::lock_guard<std::mutex> l(m);
            uint32_t n = 0;
            const ErvAccount* a = f ? erv_accounts(f, &n) : nullptr;
            for (uint32_t k = 0; k < n; ++k) {
                if (a[k].name[0]) Learn(a[k].platform_id, a[k].name, date);
                if (a[k].slot == ERV_SLOT_LOCAL) ++recorders[a[k].platform_id];
            }
            read.insert(U8(p.filename().wstring()));
            if (++done % 50 == 0) Save();
        }
        if (f) erv_close(f);
    }
}

void Search(std::vector<fs::path> files) {
    std::atomic<size_t> next{0};
    std::vector<std::thread> pool;
    const unsigned n = std::clamp(std::thread::hardware_concurrency() / 3, 1u, 4u);
    for (unsigned i = 0; i < n; ++i) pool.emplace_back([&] { Work(files, next); });
    for (std::thread& t : pool) t.join();
    std::lock_guard<std::mutex> l(m);
    if (done) Save();
    total = 0;
}

void Halt() {
    stop = true;
    if (worker.joinable()) worker.join();
    stop = false;
}

// The user's own account: the one that made most of the recordings here.
uint64_t Mine() {   // m held
    uint64_t best = 0;
    int n = 0, all = 0;
    for (auto& [id, c] : recorders) {
        all += c;
        if (c > n) n = c, best = id;
    }
    return n * 2 > all ? best : 0;
}

}  // namespace

void Init(const fs::path& path, std::vector<fs::path> dirs) {
    std::lock_guard<std::mutex> l(m);
    store = path, folders = std::move(dirs);
    Load();
}

void SetFolders(std::vector<fs::path> dirs) {
    std::lock_guard<std::mutex> l(m);
    folders = std::move(dirs);
}

void Opened(const Replay& r) {
    Halt();
    std::vector<fs::path> files;
    {
        std::lock_guard<std::mutex> l(m);
        wanted.clear();
        std::vector<fs::path> dirs = folders;
        double date = 0;
        for (const Part& part : r.parts) {
            if (const double d = DateOf(part.path)) date = d;
            dirs.push_back(part.path.parent_path());
            for (const Person& p : part.people) {
                if (p.recorded_name) Learn(p.account, p.name, DateOf(part.path));
                else if (p.account && (!names.count(p.account) || names[p.account].name.empty())) wanted.insert(p.account);
                if (p.recorder && read.insert(U8(part.path.filename().wstring())).second) ++recorders[p.account];
            }
        }
        Save();
        // the user's own name is not worth a search: they are "You"
        wanted.erase(Mine());
        if (wanted.empty()) return;
        std::set<std::string> seen;
        for (const fs::path& d : dirs) {
            std::error_code ec;
            for (const auto& it : fs::directory_iterator(d, ec)) {
                if (it.path().extension() != L".echodemo") continue;
                const std::string n = U8(it.path().filename().wstring());
                if (!read.count(n) && seen.insert(n).second) files.push_back(it.path());
            }
        }
        // the same people play around the same days
        auto day = [](double x) { return floor(x / 1e6) + floor(fmod(x, 1e6) / 1e4) / 24.0; };
        std::stable_sort(files.begin(), files.end(), [&](const fs::path& a, const fs::path& b) {
            return fabs(day(DateOf(a)) - day(date)) < fabs(day(DateOf(b)) - day(date));
        });
    }
    if (files.empty()) return;
    done = 0, total = int(files.size());
    worker = std::thread(Search, std::move(files));
}

bool Apply(Replay& r) {
    static uint32_t applied = 0;
    static const void* to = nullptr;
    std::lock_guard<std::mutex> l(m);
    const void* now = r.parts.empty() ? nullptr : r.parts.data();
    if (applied == version && to == now) return false;
    applied = version, to = now;
    const uint64_t mine = Mine();
    bool changed = false;
    for (Part& part : r.parts) {
        for (Person& p : part.people) {
            if (p.recorded_name) continue;
            std::string name;
            if (p.recorder && (p.account == mine || !mine)) continue;   // RecorderName()
            if (const auto it = names.find(p.account); it != names.end()) name = it->second.name;
            if (name.empty() && p.recorder) name = "Recorder";
            if (name.empty() || name == p.name) continue;
            p.name = name, p.from_book = name != "Recorder", changed = true;
            if (p.track >= 0) {
                part.players[size_t(p.track)].name = name;
                for (VoiceTrack& v : part.voices)
                    if (v.slot == part.players[size_t(p.track)].slot) v.name = name;
            }
        }
    }
    return changed;
}

bool Looking(int& d, int& t) {
    d = done, t = total;
    return t > 0;
}

void Shutdown() { Halt(); }

}  // namespace erv::namebook
