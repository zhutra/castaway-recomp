#include "interp.hpp"
#include "hw.hpp"
#include "ee_tier1.hpp"

#include "ps2/ee_live.hpp"
#include "ps2/generated.hpp"
#include "ps2/snapshot.hpp"
#include "ps2/os.hpp"
#include "ps2/system.hpp"
#include "dispatch_cache.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <fstream>
#include <set>
#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

namespace ps2 {

struct SoftIndex {
    std::unordered_map<std::uint32_t, const std::uint32_t *> groups;
};

bool CoveringModule::soft_entry(std::uint32_t offset) const { return soft && soft->groups.count(offset) != 0; }

namespace {

std::vector<UnitInfo> g_units;
std::vector<const UnitInfo *> g_index;
std::uint32_t g_origin = 0;
std::uint32_t g_unit_size = 1;
std::set<std::uint32_t> g_misses;
std::set<std::string> g_module_misses;

constexpr std::uint32_t kModuleMagic = 0x32524E53u;
constexpr std::uint32_t kXffMagic = 0x32666678u;

struct Instance {
    const ModuleInfo *module;
    const SoftIndex *soft;
    std::uint32_t base;
    int rank;
    std::uint64_t verified_epoch;
    const std::uint32_t *checks = module->fixed_base && module->check_count ? module->checks : nullptr;
    std::uint32_t check_count = module->check_count;
};

#ifdef PS2_DISPATCH_FAULTS
}
int g_dispatch_fault = 0;
namespace {
bool fault(int n) { return g_dispatch_fault == n; }
#else
constexpr bool fault(int) { return false; }
#endif

class InstanceList {
public:
    std::size_t size() const { return list_.size(); }
    Instance &operator[](std::size_t k) { return list_[k]; }
    auto begin() const { return list_.begin(); }
    auto end() const { return list_.end(); }
    std::uint64_t number() const { return number_; }

    Instance *insert(std::size_t k, const Instance &i) {
        if (!fault(1)) ++number_;
        return &*list_.insert(list_.begin() + static_cast<std::ptrdiff_t>(k), i);
    }
    void erase(std::size_t k) {
        if (!fault(2)) ++number_;
        list_.erase(list_.begin() + static_cast<std::ptrdiff_t>(k));
    }
    void clear() {
        if (!fault(3)) ++number_;
        list_.clear();
    }
    void replace(const std::vector<Instance> &with) {
        if (!fault(4)) ++number_;
        list_ = with;
    }
    void forget_walks() { ++number_; }

    const std::vector<Instance> &copy() const { return list_; }
    void put_back(const std::vector<Instance> &was, std::uint64_t number) {
        list_ = was;
        number_ = number;
    }

private:
    std::vector<Instance> list_;
    std::uint64_t number_ = 1;
};

std::deque<ModuleInfo> g_modules;
std::deque<int> g_ranks;
std::deque<SoftIndex> g_soft;
enum ModuleKind : std::uint8_t { kModule, kViewCovers, kViewPartial };
std::deque<std::uint8_t> g_kinds;
std::deque<std::vector<std::uint32_t>> g_view_served;
std::deque<std::uint32_t> g_fail_hint;
int g_max_rank = 0;
std::uint32_t g_epoch = 0;
std::uint64_t g_soft_epoch = 1;
std::uint32_t g_module_span = 0;
bool g_relocatable = false;
InstanceList g_instances;

struct DispatchStats {
    bool on = false;
    std::uint64_t calls = 0, erased = 0, slow = 0, full_checks = 0, words = 0, slow_ns = 0, scanned = 0;
    std::uint64_t walked = 0, soft = 0, soft_words = 0, routes = 0;
};
DispatchStats g_stats;

bool loaded_at(const ModuleInfo &m, std::uint32_t base, std::uint32_t *fail_hint = nullptr) {
    if (m.fixed_base) {
        if (base != m.fixed_base) return false;
    } else if (ld32(base + (ld32(base) == kXffMagic ? 0x14u : 0x2Cu)) != m.size) {
        return false;
    }
    if (fail_hint && *fail_hint < m.check_count) {
        const std::uint32_t h = *fail_hint;
        if (ld32(base + m.checks[2 * h]) != m.checks[2 * h + 1] || (h && fault(15))) {
            if (g_stats.on) {
                ++g_stats.full_checks;
                ++g_stats.words;
            }
            return false;
        }
    }
    std::uint32_t k = 0;
    for (; k < m.check_count; ++k)
        if (ld32(base + m.checks[2 * k]) != m.checks[2 * k + 1]) {
            if (g_stats.on) {
                ++g_stats.full_checks;
                g_stats.words += k + 1;
            }
            if (fail_hint) *fail_hint = k;
            return false;
        }
    if (g_stats.on) {
        ++g_stats.full_checks;
        g_stats.words += k;
    }
    return true;
}

std::uint32_t g_spot_cursor = 0;

struct StaleRecord {
    const ModuleInfo *module;
    std::uint32_t base;
    std::uint64_t audited = 0;
    std::uint64_t calls = 0;
    std::uint32_t episodes = 0;
    std::uint32_t differing = 0;
    std::uint32_t zeroed = 0;
    std::uint32_t first_word = 0;
    std::uint32_t first_pc = 0;
};
std::deque<StaleRecord> g_stale;
std::uint64_t g_audit_calls = 0, g_audit_stale_calls = 0;

void print_stale(const StaleRecord &r, const char *note) {
    std::fprintf(stderr, "[window] stale: module %s at 0x%08X served %llu calls after its memory changed (first changed word at 0x%08X, %u of %u check words differ, %u of them zero now, pc 0x%08X)%s\n",
                 r.module->name, r.base, static_cast<unsigned long long>(r.calls), r.first_word, r.differing, r.module->check_count, r.zeroed, r.first_pc, note);
}

void audit_summary() {
    std::uint32_t episodes = 0;
    for (const StaleRecord &r : g_stale) {
        std::fprintf(stderr, "[window] audit: module %s at 0x%08X, %u check words: %llu calls checked fully, %u stale episodes\n", r.module->name, r.base,
                     r.module->check_count, static_cast<unsigned long long>(r.audited), r.episodes);
        if (r.calls) print_stale(r, " [open at the last audited call]");
        episodes += r.episodes;
    }
    std::fprintf(stderr, "[window] audit: %llu calls checked fully, %llu of them served stale code (%u episodes in %zu module/base pairs)\n",
                 static_cast<unsigned long long>(g_audit_calls), static_cast<unsigned long long>(g_audit_stale_calls), episodes, g_stale.size());
}

StaleRecord &stale_record(const ModuleInfo *m, std::uint32_t base) {
    for (StaleRecord &r : g_stale)
        if (r.module == m && r.base == base) return r;
    g_stale.push_back(StaleRecord{m, base});
    return g_stale.back();
}

std::uint32_t audit_interval() {
    static const std::uint32_t every = [] {
        const char *text = std::getenv("PS2_WINDOW_AUDIT");
        if (!text) return 0u;
        ps2::os::at_exit(audit_summary);
        const unsigned long n = std::strtoul(text, nullptr, 10);
        return n > 1 ? static_cast<std::uint32_t>(n) : 1u;
    }();
    return every;
}

[[gnu::noinline]] const Instance *in_place(Instance &i, std::uint32_t pc) {
    static const bool full = std::getenv("PS2_WINDOW_FULL") != nullptr;
    static const std::uint32_t every = audit_interval();
    static std::uint32_t countdown = 0;
    if (full || !i.module->fixed_base || i.verified_epoch != g_soft_epoch) {
        if (!loaded_at(*i.module, i.base)) return nullptr;
        i.verified_epoch = g_soft_epoch;
        return &i;
    }
    if (!i.module->check_count) return &i;
    const std::uint32_t c = g_spot_cursor++ % i.module->check_count;
    const bool spot = ld32(i.base + i.module->checks[2 * c]) == i.module->checks[2 * c + 1];
    if (every && ++countdown >= every) [[unlikely]] {
        countdown = 0;
        ++g_audit_calls;
        std::uint32_t differing = 0, zeroed = 0, first = 0;
        for (std::uint32_t k = 0; k < i.module->check_count; ++k)
            if (const std::uint32_t now = ld32(i.base + i.module->checks[2 * k]); now != i.module->checks[2 * k + 1]) {
                if (!differing++) first = i.module->checks[2 * k];
                zeroed += now == 0;
            }
        StaleRecord &r = stale_record(i.module, i.base);
        ++r.audited;
        if (spot && differing) {
            ++g_audit_stale_calls;
            if (!r.calls) {
                r.differing = differing;
                r.zeroed = zeroed;
                r.first_word = i.base + first;
                r.first_pc = pc;
                if (!r.episodes++)
                    std::fprintf(stderr, "[window] stale: module %s at 0x%08X runs although %u of %u check words changed (first at 0x%08X, %u of them zero now, pc 0x%08X)\n",
                                 r.module->name, r.base, differing, r.module->check_count, r.first_word, zeroed, pc);
            }
            ++r.calls;
        } else if (r.calls) {
            print_stale(r, spot ? " [the memory is as translated again]" : "");
            r.calls = 0;
        }
    }
    return spot ? &i : nullptr;
}

struct UnitWords {
    const UnitInfo *unit;
    std::uint32_t first, count;
};
std::vector<UnitWords> g_unit_groups;
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_unit_words;
constexpr std::uint32_t kUnitSamples = 8, kSampleWords = 4;

Instance *add_instance(std::uint32_t base, const ModuleInfo *m, int rank, const SoftIndex *soft = nullptr) {
    std::size_t at = 0;
    while (at < g_instances.size() && g_instances[at].rank >= rank) ++at;
    check_program_units();
    return g_instances.insert(at, Instance{m, soft && !soft->groups.empty() ? soft : nullptr, base, rank, g_soft_epoch});
}

const UnitInfo *module_unit(const ModuleInfo &m, std::uint32_t offset) {
    for (std::uint32_t k = 0; k < m.count; ++k)
        if (offset - m.units[k].base < m.units[k].size) return &m.units[k];
    return nullptr;
}

std::uint16_t module_entry(const Instance &i, std::uint32_t pc, const UnitInfo *&unit) {
    unit = module_unit(*i.module, pc - i.base);
    const std::uint16_t entry = unit ? unit->entries[(pc - i.base - unit->base) >> 2] : 0;
    if (entry && i.soft) {
        if (const auto at = i.soft->groups.find(pc - i.base); at != i.soft->groups.end()) {
            if (!soft_ok(i.base, at->second)) return 0;
        }
    }
    return entry;
}

struct Resolved {
    const Instance *instance = nullptr;
    const UnitInfo *unit = nullptr;
    std::uint16_t entry = 0;
};

Resolved resolve_modules(std::uint32_t pc, bool needs_entry, bool serving);
Resolved resolve_header(std::uint32_t pc, bool needs_entry);

void drop_instance(std::size_t k) {
    if (g_stats.on) ++g_stats.erased;
    g_instances.erase(k);
    ++g_soft_epoch;
}

Resolved walk_instances(std::uint32_t pc, bool needs_entry, std::size_t k = 0, bool serving = false) {
    const UnitInfo *unit = nullptr;
    while (k < g_instances.size()) {
        Instance &i = g_instances[k];
        if (pc - i.base >= i.module->size) {
            ++k;
            continue;
        }
        if (!in_place(i, pc)) {
            drop_instance(k);
            continue;
        }
        if (!needs_entry) return {&i, nullptr, 0};
        if (const std::uint16_t entry = module_entry(i, pc, unit)) return {&i, unit, entry};
        serving = true;
        ++k;
    }
    return resolve_modules(pc, needs_entry, serving);
}

struct alignas(64) Route {
    std::uint64_t list = 0;
    std::uint32_t pc = 0;
    std::uint32_t asked = 0, before = 0;
    std::uint32_t instance = 0;
    std::uint32_t entry = 0;
    std::uint32_t modules = 0, later = 0;
    const UnitInfo *unit = nullptr;
    const std::uint32_t *group = nullptr;
};
constexpr std::uint32_t kRouteBits = 12;
constexpr std::size_t kMaxAsked = 1u << 16, kMaxAskedLists = 64;
Route g_routes[1u << kRouteBits];
std::vector<std::uint32_t> g_asked;
std::vector<std::pair<std::uint32_t, std::uint32_t>> g_asked_lists;
std::uint64_t g_asked_number = 0;

Route &route_of(std::uint32_t pc) { return g_routes[(pc * 0x9E3779B1u) >> (32 - kRouteBits)]; }

std::uint32_t share_asked(std::uint32_t count) {
    const std::uint32_t first = static_cast<std::uint32_t>(g_asked.size()) - count;
    for (const auto &[at, n] : g_asked_lists)
        if (n >= count && std::equal(g_asked.begin() + first, g_asked.end(), g_asked.begin() + at)) {
            g_asked.resize(first);
            return at;
        }
    if (g_asked_lists.size() < kMaxAskedLists) g_asked_lists.emplace_back(first, count);
    return first;
}

[[gnu::noinline]] bool make_route(Route &r, std::uint32_t pc) {
    static const bool plain = std::getenv("PS2_WINDOW_FULL") == nullptr && audit_interval() == 0;
    if (!plain) return false;
    if (g_asked.size() >= kMaxAsked) g_instances.forget_walks();
    if (g_asked_number != g_instances.number()) {
        g_asked.clear();
        g_asked_lists.clear();
        g_asked_number = g_instances.number();
    }
    if (g_stats.on) ++g_stats.routes;
    r = Route{};
    r.list = g_instances.number();
    r.pc = pc;
    for (std::size_t k = 0; k < g_instances.size(); ++k) {
        const Instance &i = g_instances[k];
        const std::uint32_t offset = pc - i.base;
        if (offset >= i.module->size) continue;
        const UnitInfo *unit = module_unit(*i.module, offset);
        const std::uint16_t entry = unit ? unit->entries[(offset - unit->base) >> 2] : 0;
        if (entry) {
            r.instance = static_cast<std::uint32_t>(k);
            r.entry = entry;
            r.unit = unit;
            if (i.soft && !fault(6))
                if (const auto at = i.soft->groups.find(offset); at != i.soft->groups.end()) r.group = at->second;
            break;
        }
        if (fault(5)) continue;
        g_asked.push_back(static_cast<std::uint32_t>(k));
        ++r.before;
    }
    r.asked = share_asked(r.before);
    if (r.entry || pc >= kRamSize) return true;
    r.modules = static_cast<std::uint32_t>(g_asked.size());
    for (int rank = g_max_rank; rank >= 0; --rank)
        for (std::size_t k = 0; k < g_modules.size(); ++k) {
            const ModuleInfo &m = g_modules[k];
            if (g_ranks[k] != rank || !m.fixed_base || pc - m.fixed_base >= m.size) continue;
            if (std::any_of(g_instances.begin(), g_instances.end(), [&](const Instance &i) { return i.module == &m; })) continue;
            g_asked.push_back(static_cast<std::uint32_t>(k));
            ++r.later;
        }
    if (fault(14) && r.later) --r.later;
    r.modules = share_asked(static_cast<std::uint32_t>(g_asked.size()) - r.modules);
    return true;
}

inline bool still_in_place(Instance &i, std::uint32_t pc, std::uint32_t ahead) {
    if (!i.checks || (i.verified_epoch != g_soft_epoch && !fault(7))) [[unlikely]] return in_place(i, pc) != nullptr;
    const std::uint32_t *check = i.checks + 2 * (g_spot_cursor % i.check_count);
    if (!fault(8)) ++g_spot_cursor;
    const std::uint32_t at = i.base + check[0];
    __builtin_prefetch(check + 2 * ahead);
    __builtin_prefetch(g_ram + ((at + 4 * ahead) & (kRamSize - 1)));
    return ld32(at) == check[1];
}

bool soft_same(std::uint32_t base, const std::uint32_t *group) {
    for (std::uint32_t r = 0; r < group[1]; ++r) {
        const std::uint32_t *range = group + 2 + 3 * r;
        const std::uint32_t at = base + range[0], words = range[1];
        const std::uint32_t *expected = group + range[2];
        if (at >= kRamSize || words > (kRamSize - at) / 4u) [[unlikely]] return soft_ok(base, group);
        const std::uint8_t *now = g_ram + at;
        std::uint32_t k = 0;
        for (; k + 8 <= words; k += 8) {
            std::uint32_t differ = 0;
            for (std::uint32_t n = k; n < k + 8; ++n) differ |= load<std::uint32_t>(now + 4 * n) ^ expected[n];
            if (differ) return false;
        }
        if (fault(9)) continue;
        for (; k < words; ++k)
            if (load<std::uint32_t>(now + 4 * k) != expected[k]) return false;
    }
    return true;
}

[[gnu::noinline]] Resolved walk_on(std::uint32_t pc, std::size_t k, bool gone, bool serving) {
    if (gone) drop_instance(k);
    return walk_instances(pc, true, k + (gone ? fault(11) : 1), serving);
}

[[gnu::noinline]] Resolved resolve_later(const Route &r, std::uint32_t pc) {
    const bool serving = r.before != 0 && !fault(12);
    if (g_stats.on) return resolve_modules(pc, true, serving);
    for (std::uint32_t n = 0; n < r.later; ++n) {
        const std::uint32_t k = g_asked[r.modules + n];
        if (loaded_at(g_modules[k], g_modules[k].fixed_base, &g_fail_hint[k])) return resolve_modules(pc, true, serving);
    }
    return serving || !g_relocatable || pc >= kRamSize ? Resolved{} : resolve_header(pc, true);
}

Resolved resolve_entry(std::uint32_t pc) {
    Route &r = route_of(pc);
    if (r.list != g_instances.number() || (r.pc != pc && !fault(10))) [[unlikely]]
        if (!make_route(r, pc)) return walk_instances(pc, true);
    __builtin_prefetch(r.group);
    __builtin_prefetch(r.unit);
    const std::uint32_t *asked = g_asked.data() + r.asked;
    const std::uint32_t before = r.before, walk = before + (r.entry != 0);
    for (std::uint32_t n = 0; n < walk; ++n) {
        const std::uint32_t k = n < before ? asked[n] : r.instance;
#ifdef PS2_DISPATCH_FAULTS
        if (k >= g_instances.size()) return {};
#endif
        if (!still_in_place(g_instances[k], pc, walk)) [[unlikely]] return walk_on(pc, k, true, n != 0);
    }
    if (!r.entry) return resolve_later(r, pc);
    const Instance &i = g_instances[r.instance];
    if (r.group && !soft_same(i.base, r.group)) [[unlikely]] return walk_on(pc, r.instance, false, true);
    return {&i, r.unit, static_cast<std::uint16_t>(r.entry)};
}

struct LookupCheck {
    bool on = false;
    std::uint64_t compared = 0, differences = 0;
};
LookupCheck g_lookup_check;
bool g_lookup_watched = false;

void lookup_check_summary() {
    std::fprintf(stderr, "[lookup] %llu lookups made twice, %llu differences\n", static_cast<unsigned long long>(g_lookup_check.compared),
                 static_cast<unsigned long long>(g_lookup_check.differences));
}

Resolved resolve_twice(std::uint32_t pc) {
    const std::vector<Instance> before = g_instances.copy();
    const std::uint64_t number = g_instances.number(), epoch = g_soft_epoch;
    const std::uint32_t cursor = g_spot_cursor;
    const DispatchStats stats = g_stats;
    const auto place = [](const Resolved &r) { return r.instance ? r.instance - &g_instances[0] : -1; };

    std::deque<std::uint32_t> hints(g_fail_hint.size(), 0u);
    hints.swap(g_fail_hint);
    const Resolved old = walk_instances(pc, true);
    hints.swap(g_fail_hint);
    const auto old_place = place(old);
    const std::vector<Instance> old_list = g_instances.copy();
    const std::uint64_t old_epoch = g_soft_epoch;
    const std::uint32_t old_cursor = g_spot_cursor;

    g_instances.put_back(before, number);
    g_soft_epoch = epoch;
    g_spot_cursor = cursor;
    g_stats = stats;
    const Resolved now = resolve_entry(pc);

    const char *what = nullptr;
    if (place(now) != old_place || now.unit != old.unit || now.entry != old.entry) what = "answer";
    else if (g_soft_epoch != old_epoch) what = "epoch";
    else if (g_spot_cursor != old_cursor) what = "cursor";
    else if (!std::equal(old_list.begin(), old_list.end(), g_instances.begin(), g_instances.end(), [](const Instance &a, const Instance &b) {
                 return a.base == b.base && a.module == b.module && a.rank == b.rank && a.soft == b.soft && a.verified_epoch == b.verified_epoch;
             })) what = "list";
    ++g_lookup_check.compared;
    if (what && !g_lookup_check.differences++) {
        std::fprintf(stderr, "[lookup] another %s for 0x%08X: the long way %s entry %u, remembered %s entry %u (epoch %llu and %llu, cursor %u and %u, %zu and %zu instances)\n", what, pc,
                     old_place >= 0 ? old_list[static_cast<std::size_t>(old_place)].module->name : "nothing", old.entry, now.instance ? now.instance->module->name : "nothing", now.entry,
                     static_cast<unsigned long long>(old_epoch), static_cast<unsigned long long>(g_soft_epoch), old_cursor, g_spot_cursor, old_list.size(), g_instances.size());
        halt("the module lookup's check found a difference");
    }
    return now;
}

Resolved resolve_watched(std::uint32_t pc) {
    if (g_stats.on) {
        ++g_stats.calls;
        g_stats.scanned += g_instances.size();
    }
    const Resolved now = g_lookup_check.on ? resolve_twice(pc) : resolve_entry(pc);
    if (const Route &r = route_of(pc); g_stats.on && r.pc == pc && r.list == g_instances.number()) {
        g_stats.walked += r.before + (r.entry != 0);
        if (r.group) {
            ++g_stats.soft;
            for (std::uint32_t g = 0; g < r.group[1]; ++g) g_stats.soft_words += r.group[3 + 3 * g];
        }
    }
    return now;
}

Resolved resolve_instance(std::uint32_t pc, bool needs_entry = false) {
    if (!needs_entry) return walk_instances(pc, false);
    if (g_lookup_watched) [[unlikely]] return resolve_watched(pc);
    return resolve_entry(pc);
}

Resolved resolve_modules(std::uint32_t pc, bool needs_entry, bool serving) {
    const UnitInfo *unit = nullptr;
    if (g_modules.empty() || pc >= kRamSize) return {};
    struct SlowTimer {
        std::chrono::steady_clock::time_point began;
        SlowTimer() {
            if (g_stats.on) {
                ++g_stats.slow;
                began = std::chrono::steady_clock::now();
            }
        }
        ~SlowTimer() {
            if (g_stats.on) g_stats.slow_ns += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - began).count());
        }
    } slow_timer;
    for (int rank = g_max_rank; rank >= 0; --rank) {
        for (std::size_t k = 0; k < g_modules.size(); ++k) {
            const ModuleInfo &m = g_modules[k];
            if (g_ranks[k] != rank) continue;
            if (m.fixed_base && pc - m.fixed_base < m.size) {
                if (std::any_of(g_instances.begin(), g_instances.end(), [&](const Instance &i) { return i.module == &m; })) continue;
                if (!loaded_at(m, m.fixed_base, &g_fail_hint[k])) continue;
                const Instance *added = add_instance(m.fixed_base, &m, rank, &g_soft[k]);
                if (!needs_entry) return {added, nullptr, 0};
                if (const std::uint16_t entry = module_entry(*added, pc, unit)) return {added, unit, entry};
                serving = true;
            }
        }
    }
    if (serving) return {};
    return resolve_header(pc, needs_entry);
}

Resolved resolve_header(std::uint32_t pc, bool needs_entry) {
    const UnitInfo *unit = nullptr;
    if (!g_relocatable) return {};
    for (std::uint32_t at = pc & ~15u; pc - at < g_module_span; at -= 16) {
        if (const std::uint32_t magic = ld32(at); magic == kModuleMagic || magic == kXffMagic) {
            for (const ModuleInfo &m : g_modules)
                if (pc - at < m.size && loaded_at(m, at)) {
                    const Instance *added = add_instance(at, &m, 0);
                    if (!needs_entry) return {added, nullptr, 0};
                    const std::uint16_t entry = module_entry(*added, pc, unit);
                    return entry ? Resolved{added, unit, entry} : Resolved{};
                }
            if (magic == kModuleMagic) return {};
        }
        if (at < 16) break;
    }
    return {};
}

const Instance *instance_for(std::uint32_t pc, bool needs_entry = false) {
    return resolve_instance(pc, needs_entry).instance;
}

const UnitInfo *unit_for(std::uint32_t pc) {
    const std::uint32_t slot = (pc - g_origin) / g_unit_size;
    if (pc < g_origin || slot >= g_index.size()) return nullptr;
    return g_index[slot];
}

void record_miss(std::uint32_t pc) {
    if (const Instance *m = instance_for(pc)) {
        char token[96];
        std::snprintf(token, sizeof token, "%s:%x", m->module->name, pc - m->base);
        if (!g_module_misses.insert(token).second || g_options.misses_path.empty()) return;
        std::ofstream(os::path(g_options.misses_path), std::ios::app | std::ios::binary) << token << "\n";
        return;
    }
    if (!g_misses.insert(pc).second || g_options.misses_path.empty()) return;
    std::ofstream out(os::path(g_options.misses_path), std::ios::app | std::ios::binary);
    out << std::hex << pc << "\n";
}

}

#ifdef PS2_DISPATCH_FAULTS
std::pair<std::uint64_t, std::uint64_t> dispatch_check_counts() { return {g_lookup_check.compared, g_lookup_check.differences}; }
#endif

std::string dispatch_stats_line() {
    if (!g_stats.on) return {};
    char text[480];
    const double each = g_stats.calls ? 1.0 / static_cast<double>(g_stats.calls) : 0.0;
    std::snprintf(text, sizeof text, "module lookup: %llu calls (%.1f instances in the list, %.1f of them walked, %.2f soft entries with %.1f words compared each), %llu walks remembered, %llu instances dropped, %llu went on to the module list taking %.1f ms, %llu full checks over %llu words",
                  static_cast<unsigned long long>(g_stats.calls), static_cast<double>(g_stats.scanned) * each, static_cast<double>(g_stats.walked) * each,
                  static_cast<double>(g_stats.soft) * each, static_cast<double>(g_stats.soft_words) * each, static_cast<unsigned long long>(g_stats.routes),
                  static_cast<unsigned long long>(g_stats.erased), static_cast<unsigned long long>(g_stats.slow), static_cast<double>(g_stats.slow_ns) / 1e6,
                  static_cast<unsigned long long>(g_stats.full_checks), static_cast<unsigned long long>(g_stats.words));
    g_stats = DispatchStats{};
    g_stats.on = true;
    return text;
}

void register_units(const UnitInfo *units, std::uint32_t count) {
    audit_interval();
    g_units.assign(units, units + count);
    if (g_units.empty()) return;
    std::sort(g_units.begin(), g_units.end(), [](const UnitInfo &a, const UnitInfo &b) { return a.base < b.base; });
    g_origin = g_units.front().base;
    g_unit_size = g_units.front().size;
    g_index.assign((g_units.back().base - g_origin) / g_unit_size + 1, nullptr);
    for (const UnitInfo &u : g_units) g_index[(u.base - g_origin) / g_unit_size] = &u;
    g_unit_groups.clear();
    g_unit_words.clear();
}

void note_program_words() {
    g_unit_groups.clear();
    g_unit_words.clear();
    for (const UnitInfo &u : g_units) {
        std::vector<std::uint32_t> entries;
        for (std::uint32_t at = 0; at + 4 * kSampleWords <= u.size; at += 4)
            if (u.entries[at >> 2] && u.base + at + 4 * kSampleWords <= kRamSize) entries.push_back(u.base + at);
        if (entries.empty()) continue;
        const std::uint32_t first = static_cast<std::uint32_t>(g_unit_words.size());
        const std::size_t samples = std::min<std::size_t>(entries.size(), kUnitSamples);
        for (std::size_t k = 0; k < samples; ++k)
            for (std::uint32_t w = 0; w < kSampleWords; ++w) {
                const std::uint32_t at = entries[k * entries.size() / samples] + 4 * w;
                g_unit_words.emplace_back(at, ld32(at));
            }
        g_unit_groups.push_back({&u, first, static_cast<std::uint32_t>(g_unit_words.size()) - first});
    }
}

void check_program_units() {
    if (g_index.empty()) return;
    std::uint32_t off = 0, on = 0, low = 0xFFFFFFFFu, high = 0;
    for (const UnitWords &u : g_unit_groups) {
        std::uint32_t changed = 0;
        for (std::uint32_t k = u.first; k < u.first + u.count; ++k) changed += ld32(g_unit_words[k].first) != g_unit_words[k].second;
        const UnitInfo *&slot = g_index[(u.unit->base - g_origin) / g_unit_size];
        const bool gone = changed * 2 > u.count;
        if (gone == (slot == nullptr)) continue;
        slot = gone ? nullptr : u.unit;
        ++(gone ? off : on);
        low = std::min(low, u.unit->base);
        high = std::max(high, u.unit->base + u.unit->size);
    }
    if (!off && !on) return;
    static int said = 0;
    if (said < 20 && ++said)
        std::fprintf(stderr, "[ee] other code lies over the program's own at 0x%08X..0x%08X: %u of its %zu units switched off, %u on again%s\n", low, high, off, g_unit_groups.size(), on,
                     said == 20 ? " (not said again)" : "");
}

void set_program_units(bool on) {
    static std::vector<const UnitInfo *> parked;
    if (!on && !g_index.empty()) parked.swap(g_index), g_index.clear();
    else if (on && g_index.empty() && !parked.empty()) {
        g_index.swap(parked);
        check_program_units();
    }
}

bool program_units_on() { return !g_index.empty() || g_units.empty(); }

void register_modules(const ModuleInfo *modules, std::uint32_t count) {
    g_modules.assign(modules, modules + count);
    g_ranks.assign(count, 0);
    g_soft.assign(count, SoftIndex{});
    g_kinds.assign(count, kModule);
    g_view_served.assign(count, {});
    g_fail_hint.assign(count, 0u);
    g_max_rank = 0;
    ++g_epoch;
    ++g_soft_epoch;
    g_instances.clear();
    g_module_span = 0;
    g_relocatable = false;
    audit_interval();
    for (std::uint32_t k = 0; k < count; ++k) {
        g_module_span = std::max(g_module_span, modules[k].size);
        g_relocatable = g_relocatable || !modules[k].fixed_base;
    }
}

void add_modules(const ModuleInfo *modules, std::uint32_t count) { (void)add_modules_ranked(modules, count, 0); }

void invalidate_window_instances() {
    g_instances.clear();
    check_program_units();
    ++g_soft_epoch;
}

void checkpoint_dispatch(bool saving) {
    static std::vector<Instance> instances;
    static decltype(g_index) index;
    static std::uint64_t epoch;
    static std::uint32_t cursor;
    static std::uint64_t predicted = 1ull << 63;
    if (saving) {
        instances = g_instances.copy();
        index = g_index;
        epoch = g_soft_epoch;
        cursor = g_spot_cursor;
        if (predicted <= epoch) predicted = epoch + 1;
        g_soft_epoch = predicted;
    } else {
        g_instances.replace(instances);
        g_index.swap(index);
        predicted = g_soft_epoch + 1;
        g_soft_epoch = epoch;
        g_spot_cursor = cursor;
    }
}

const std::uint64_t *soft_epoch_ptr() { return &g_soft_epoch; }

void bump_soft_epoch() { ++g_soft_epoch; }

namespace {

bool parse_soft_index(const ModuleInfo &m, const SoftChecks &sc, SoftIndex &out) {
    if (!sc.words) return sc.count == 0;
    if (!sc.count) return true;
    const std::uint32_t *words = sc.words;
    const std::uint32_t total = sc.count;
    const std::uint32_t groups_end = words[0];
    if (groups_end < 1u || groups_end > total) return false;
    std::uint32_t at = 1u;
    while (at < groups_end) {
        if (groups_end - at < 2u) return false;
        const std::uint32_t entry = words[at];
        const std::uint32_t ranges = words[at + 1];
        if (!ranges || (entry & 3u) != 0u || entry >= m.size) return false;
        if (ranges > (groups_end - at - 2u) / 3u) return false;
        std::uint32_t prev_end = 0u;
        for (std::uint32_t i = 0; i < ranges; ++i) {
            const std::uint32_t *r = words + at + 2u + 3u * i;
            const std::uint32_t off = r[0], len = r[1], rel = r[2];
            if (!len || (off & 3u) != 0u || off > m.size || len > (m.size - off) / 4u) return false;
            if (i && off < prev_end) return false;
            prev_end = off + 4u * len;
            if (rel > total - at || len > total - at - rel) return false;
            if (at + rel < groups_end) return false;
        }
        if (!out.groups.emplace(entry, words + at).second) return false;
        at += 2u + 3u * ranges;
    }
    return at == groups_end;
}

void push_module(const ModuleInfo &m, int rank, ModuleKind kind, std::vector<std::uint32_t> &&served, SoftIndex &&soft) {
    g_modules.push_back(m);
    g_ranks.push_back(rank);
    g_kinds.push_back(kind);
    g_view_served.push_back(std::move(served));
    g_fail_hint.push_back(0u);
    g_soft.push_back(std::move(soft));
    g_module_span = std::max(g_module_span, m.size);
    g_relocatable = g_relocatable || !m.fixed_base;
    if (!fault(13)) g_instances.forget_walks();
}

}

bool add_modules_ranked(const ModuleInfo *modules, std::uint32_t count, int rank, const SoftChecks *soft) {
    std::vector<SoftIndex> parsed(count);
    if (soft) {
        for (std::uint32_t k = 0; k < count; ++k) {
            if (!parse_soft_index(modules[k], soft[k], parsed[k])) {
                std::fprintf(stderr, "[ee] ignoring module %s: invalid soft check table\n",
                             modules[k].name ? modules[k].name : "(unnamed)");
                return false;
            }
        }
    }
    for (std::uint32_t k = 0; k < count; ++k) push_module(modules[k], rank, kModule, {}, std::move(parsed[k]));
    ++g_epoch;
    ++g_soft_epoch;
    if (rank > g_max_rank) g_max_rank = rank;
    if (rank > 0) g_instances.clear();
    return true;
}

void add_view_module(const ModuleInfo &view, int rank, bool covers, std::vector<std::uint32_t> served_offs) {
    push_module(view, rank, covers ? kViewCovers : kViewPartial, std::move(served_offs), {});
    ++g_epoch;
    ++g_soft_epoch;
    if (rank > g_max_rank) g_max_rank = rank;
    if (rank > 0) g_instances.clear();
}

std::vector<CoveringModule> modules_covering(std::uint32_t pc) {
    std::vector<CoveringModule> out;
    for (std::size_t k = 0; k < g_modules.size(); ++k)
        if (g_kinds[k] == kModule && g_modules[k].fixed_base && pc - g_modules[k].fixed_base < g_modules[k].size) out.push_back({&g_modules[k], g_ranks[k], &g_soft[k]});
    return out;
}

bool window_reused(std::uint32_t base, std::uint32_t size) {
    for (std::size_t k = 0; k < g_modules.size(); ++k) {
        const ModuleInfo &m = g_modules[k];
        if (g_kinds[k] == kViewCovers && base >= m.fixed_base && base - m.fixed_base <= m.size && size <= m.size - (base - m.fixed_base) && loaded_at(m, m.fixed_base, &g_fail_hint[k])) return true;
    }
    return false;
}

bool module_in_place(const ModuleInfo &m) { return m.fixed_base && loaded_at(m, m.fixed_base); }

bool window_module_in_place(std::uint32_t pc) { return instance_for(pc) != nullptr; }

bool view_in_place(std::uint32_t pc, UnitFn unit) {
    for (std::size_t k = 0; k < g_modules.size(); ++k) {
        if (g_kinds[k] == kModule) continue;
        const ModuleInfo &m = g_modules[k];
        if (!m.fixed_base || pc - m.fixed_base >= m.size) continue;
        const UnitInfo *u = module_unit(m, pc - m.fixed_base);
        if (!u || u->function != unit) continue;
        const std::uint32_t off = pc - m.fixed_base;
        const auto &served = g_view_served[k];
        if (std::binary_search(served.begin(), served.end(), off) && loaded_at(m, m.fixed_base, &g_fail_hint[k])) return true;
    }
    return false;
}

int serving_rank(std::uint32_t pc) {
    if (const Instance *i = instance_for(pc, true)) return i->rank;
    return -1;
}

bool window_covered(std::uint32_t base, std::uint32_t size) {
    for (std::size_t k = 0; k < g_modules.size(); ++k) {
        const ModuleInfo &m = g_modules[k];
        if (g_kinds[k] != kViewPartial && m.fixed_base && base >= m.fixed_base && base - m.fixed_base <= m.size && size <= m.size - (base - m.fixed_base) && loaded_at(m, m.fixed_base, &g_fail_hint[k])) return true;
    }
    return false;
}

std::string module_report(std::uint32_t pc) {
    std::size_t covering = 0, changed = 0;
    std::string example;
    for (std::size_t i = 0; i < g_modules.size(); ++i) {
        const ModuleInfo &m = g_modules[i];
        if (g_kinds[i] != kModule || !m.fixed_base || pc - m.fixed_base >= m.size) continue;
        ++covering;
        std::uint32_t bad = 0, first = 0;
        for (std::uint32_t k = 0; k < m.check_count; ++k)
            if (ld32(m.fixed_base + m.checks[2 * k]) != m.checks[2 * k + 1] && !bad++) first = m.checks[2 * k];
        if (!bad) continue;
        if (!changed++) {
            char text[160];
            std::snprintf(text, sizeof text, "; first of them: %s, %u of %u checks differ, the first at 0x%08X", m.name, bad, m.check_count, m.fixed_base + first);
            example = text;
        }
    }
    char text[96];
    std::snprintf(text, sizeof text, "%zu modules cover it, %zu of them are not in place", covering, changed);
    return text + example;
}

bool has_code(std::uint32_t pc) {
    const UnitInfo *u = unit_for(pc);
    if (u && u->entries[(pc - u->base) >> 2] != 0) return true;
    return instance_for(pc, true) != nullptr;
}

void filter_served_addrs(std::vector<std::uint32_t> &addrs, std::uint32_t base, std::uint32_t size, bool keep_served) {
    if (addrs.empty()) return;
    const std::uint32_t end = base + size;
    for (std::size_t k = 0; k < g_instances.size(); ++k) {
        Instance &i = g_instances[k];
        if (i.base >= end || i.base + i.module->size <= base) continue;
        if (!in_place(i, i.base)) {
            g_instances.erase(k);
            --k;
            ++g_soft_epoch;
        }
    }
    for (int rank = g_max_rank; rank >= 0; --rank) {
        for (std::size_t k = 0; k < g_modules.size(); ++k) {
            const ModuleInfo &m = g_modules[k];
            if (g_ranks[k] != rank || !m.fixed_base) continue;
            if (m.fixed_base >= end || m.fixed_base + m.size <= base) continue;
            if (std::any_of(g_instances.begin(), g_instances.end(), [&](const Instance &i) { return i.module == &m; })) continue;
            if (loaded_at(m, m.fixed_base, &g_fail_hint[k])) add_instance(m.fixed_base, &m, rank, &g_soft[k]);
        }
    }
    std::vector<const Instance *> active;
    for (const Instance &i : g_instances)
        if (i.base < end && i.base + i.module->size > base) active.push_back(&i);

    std::vector<std::uint8_t> served(addrs.size(), 0);
    for (std::size_t n = 0; n < addrs.size(); ++n) {
        const std::uint32_t pc = addrs[n];
        const UnitInfo *u = unit_for(pc);
        if (u && u->entries[(pc - u->base) >> 2] != 0) {
            served[n] = 1;
            continue;
        }
        for (const Instance *inst : active) {
            if (pc - inst->base >= inst->module->size) continue;
            const UnitInfo *mu = nullptr;
            if (module_entry(*inst, pc, mu)) {
                served[n] = 1;
                break;
            }
        }
    }
    if (g_relocatable)
        for (std::size_t n = 0; n < addrs.size(); ++n)
            if (!served[n]) served[n] = has_code(addrs[n]);
    std::size_t kept = 0;
    for (std::size_t n = 0; n < addrs.size(); ++n)
        if (static_cast<bool>(served[n]) == keep_served) addrs[kept++] = addrs[n];
    addrs.resize(kept);
}

namespace {

struct InterpRange {
    bool on = false;
    std::uint32_t lo = 0, hi = 0;
};
InterpRange g_forced;
bool g_force_tier1 = false;

}

void read_dispatch_switches() {
    g_stats.on = std::getenv("PS2_DISPATCH_STATS") != nullptr;
    if (!g_lookup_check.on && std::getenv("PS2_DISPATCH_CHECK") != nullptr) {
        g_lookup_check.on = true;
        ps2::os::at_exit(lookup_check_summary);
    }
    g_lookup_watched = g_stats.on || g_lookup_check.on;
#ifndef __EMSCRIPTEN__
    InterpRange r;
    if (const char *s = std::getenv("PS2_INTERP_RANGE"); s && *s) {
        if (std::string(s) == "all") r = {true, 0, 0xFFFFFFFFu};
        else if (std::sscanf(s, "%x,%x", &r.lo, &r.hi) == 2) r.on = true;
    }
    if (r.on && !(g_forced.on && g_forced.lo == r.lo && g_forced.hi == r.hi))
        std::fprintf(stderr, "[interp] code entered in 0x%08X..0x%08X runs in the interpreter\n", r.lo, r.hi);
    g_forced = r;
    g_force_tier1 = ee::tier1::supported && os::env("PS2_EE_TIER1") == "all" && !r.on;
#endif
}

bool interp_forced_any() { return g_forced.on; }
bool interp_forced(std::uint32_t pc) { return g_forced.on && pc - g_forced.lo < g_forced.hi - g_forced.lo; }

bool async_for_misses() {
#ifdef __EMSCRIPTEN__
    return false;
#else
    static const bool on = [] {
        const char *s = std::getenv("PS2_EE_INTERP");
        return s && *s && std::string(s) != "0";
    }();
    return on || (ee::tier1::supported && ee::live::started());
#endif
}

std::uint32_t modules_epoch() { return g_epoch; }

bool code_translated(std::uint32_t pc) { return !g_force_tier1 && !interp_forced(pc) && has_code(pc); }

bool same_image(std::uint32_t from, std::uint32_t target) {
    const std::uint32_t end = g_origin + static_cast<std::uint32_t>(g_index.size()) * g_unit_size;
    const bool a = from - g_origin < end - g_origin, b = target - g_origin < end - g_origin;
    if (a || b) return a && b;
    return (from > target ? from - target : target - from) < 0x400000u;
}

void call_quiet(Cpu &c, std::uint32_t target, std::uint32_t depth) {
    if (depth >= kMaxDepth) {
        c.pc = target;
        return;
    }
    if (!g_force_tier1 && !interp_forced(target) && !(target & kUnwind)) {
        const UnitInfo *u = unit_for(target);
        if (const std::uint16_t id = u ? u->entries[(target - u->base) >> 2] : 0) [[clang::musttail]] return u->function(c, id, depth);
        if (const Resolved r = resolve_instance(target, true); r.instance) {
            c.base = r.instance->base;
            hw::g_store_probe.changed = hw::g_store_probe.live = true;
            [[clang::musttail]] return r.unit->function(c, r.entry, depth);
        }
        if (async_for_misses()) {
#ifndef __EMSCRIPTEN__
            if (!snapshot::speculating() && ee::live::translate_missing_async(target)) [[clang::musttail]] return call_quiet(c, target, depth);
#endif
            [[clang::musttail]] return interpret_from(c, target, depth);
        }
        c.pc = target;
        [[clang::musttail]] return dispatch(c, 0u, depth);
    }
    [[clang::musttail]] return interpret_from(c, target, depth);
}

void interp_note_miss(std::uint32_t pc) {
#ifndef __EMSCRIPTEN__
    if (!snapshot::speculating() && !g_force_tier1 && async_for_misses()) ee::live::translate_missing_async(pc);
#else
    (void)pc;
#endif
}

void delay_slot_at(Cpu &c, std::uint32_t to);

void missing_code(Cpu &c, std::uint32_t pc) {
    record_miss(pc);
    char reason[64];
    std::snprintf(reason, sizeof reason, "missing code at 0x%08X (ra 0x%08X)", pc, c.r[31].w[0]);
    std::fprintf(stderr, "[ee] no translated code at 0x%08X (ra 0x%08X)\n", pc, c.r[31].w[0]);
    for (int i = 1; i < 32; i += 4)
        std::fprintf(stderr, "[ee]   r%-2d %08X %08X %08X %08X\n", i, c.r[i].w[0], c.r[i + 1].w[0], c.r[i + 2].w[0], i + 3 < 32 ? c.r[i + 3].w[0] : 0u);
    halt(reason);
    c.pc = pc | kUnwind;
}

void dispatch(Cpu &c, std::uint32_t entry, std::uint32_t depth) {
    if (entry & 2u) [[unlikely]] return delay_slot_at(c, entry & ~3u);
    if (entry & 1u) [[unlikely]] [[clang::musttail]] return interpret_from(c, entry, depth);
    const std::uint32_t pc = c.pc;
    if (pc & kUnwind) return;
    if (pc == kHandlerReturn || pc == kIdle) return;
    if (g_force_tier1 || (g_forced.on && interp_forced(pc))) [[clang::musttail]] return interpret(c, 0u, depth);
    const UnitInfo *u = unit_for(pc);
    const std::uint16_t id = u ? u->entries[(pc - u->base) >> 2] : 0;
    if (!id) {
        for (bool translated = false;; translated = true) {
            if (const Resolved r = resolve_instance(pc, true); r.instance) {
                c.base = r.instance->base;
                hw::g_store_probe.changed = hw::g_store_probe.live = true;
                [[clang::musttail]] return r.unit->function(c, r.entry, depth);
            }
#ifndef __EMSCRIPTEN__
            if (snapshot::speculating()) [[clang::musttail]] return interpret(c, 0u, depth);
            if (async_for_misses()) {
                if (!translated && ee::live::translate_missing_async(pc)) continue;
                [[clang::musttail]] return interpret(c, 0u, depth);
            }
#endif
            if constexpr (ee::tier1::supported) break;
            if (translated || !ee::live::translate_missing(pc)) break;
        }
        missing_code(c, pc);
        return;
    }
    [[clang::musttail]] return u->function(c, id, depth);
}

void call(Cpu &c, std::uint32_t target, std::uint32_t depth) {
    c.pc = target;
    if (depth >= kMaxDepth) return;
    [[clang::musttail]] return dispatch(c, 0, depth);
}

void bad_entry(Cpu &c, std::uint32_t unit_base) {
    std::fprintf(stderr, "[ee] bad entry into unit 0x%08X for pc 0x%08X\n", unit_base, c.pc);
    halt("bad entry");
    c.pc |= kUnwind;
}

void stop(Cpu &c, std::uint32_t pc, const char *what) {
    std::fprintf(stderr, "[ee] stopped at 0x%08X: %s\n", pc, what);
    halt(what);
    c.pc = pc | kUnwind;
}

void probe(Cpu &c, std::uint32_t pc) {
    std::fprintf(stderr, "[probe] 0x%08X a0 %08X a1 %08X a2 %08X a3 %08X ra %08X v0 %08X\n", pc, c.r[4].w[0], c.r[5].w[0], c.r[6].w[0],
                 c.r[7].w[0], c.r[31].w[0], c.r[2].w[0]);
}

void breakpoint(Cpu &c, std::uint32_t pc) {
    if (c.pc == pc + 4u && (pc & 3u) == 0 && pc < kRamSize) {
        const std::uint32_t insn = ld32(pc);
        if ((insn >> 26) != 0u || (insn & 0x3Fu) != 0x0Du) {
            c.pc = pc;
            return;
        }
    }
    std::fprintf(stderr, "[ee] break at 0x%08X (ra 0x%08X)\n", pc, c.r[31].w[0]);
}

void trap(Cpu &c, std::uint32_t pc) {
    std::fprintf(stderr, "[ee] trap at 0x%08X (ra 0x%08X)\n", pc, c.r[31].w[0]);
}

}
