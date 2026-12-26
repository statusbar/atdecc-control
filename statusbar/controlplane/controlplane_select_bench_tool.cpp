// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Pattern-selection benchmark over a synthetic control-point address space,
// comparing regex / linear scan / raw trie — and, since M2, the real
// PathAdaptor implementation (docs/history/PLAN.md §4.7).
//
// With --check the tool exits non-zero unless the real PathAdaptor selects
// the 256-of-10k pattern in under 10 us — the M2 acceptance criterion.
// Enforcement is limited to optimized builds; the hit-count correctness
// check applies always.
#include "statusbar/controlplane/controlplane.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

using namespace std;
using Clock = chrono::steady_clock;

static double ms(Clock::time_point a, Clock::time_point b)
{
    return chrono::duration<double, milli>(b - a).count();
}

// ---------- address space ----------
static vector<string> g_paths;

static void build_paths()
{
    char buf[128];
    for (int i = 0; i < 256; ++i) {
        for (char const* p : {"gain", "mute", "polarity", "delay"}) {
            snprintf(buf, sizeof buf, "/input/%d/%s", i, p);
            g_paths.push_back(buf);
        }
        for (int b = 0; b < 8; ++b) {
            for (char const* p : {"freq", "gain", "q"}) {
                snprintf(buf, sizeof buf, "/input/%d/eq/%d/%s", i, b, p);
                g_paths.push_back(buf);
            }
        }
    }
    for (int o = 0; o < 128; ++o) {
        for (char const* p : {"gain", "mute", "delay"}) {
            snprintf(buf, sizeof buf, "/output/%d/%s", o, p);
            g_paths.push_back(buf);
        }
        for (int b = 0; b < 8; ++b) {
            for (char const* p : {"freq", "gain", "q"}) {
                snprintf(buf, sizeof buf, "/output/%d/eq/%d/%s", o, b, p);
                g_paths.push_back(buf);
            }
        }
    }
}

// ---------- segment interning ----------
static uint64_t const NUMTAG = 1ull << 63;
static unordered_map<string, uint64_t> g_symtab;
// True when `s` is not empty and holds only decimal digits.
static bool is_number(string const& s)
{
    bool num = !s.empty();
    for (char c : s) {
        if ((c < '0') || (c > '9')) {
            num = false;
            break;
        }
    }
    return num;
}
// The id of a segment that is not a number: its place in the symbol table,
// which it joins when it is new.
static uint64_t symbol_id(string const& s)
{
    auto it = g_symtab.find(s);
    if (it != g_symtab.end()) {
        return it->second;
    }
    uint64_t id = g_symtab.size() + 1;
    g_symtab[s] = id;
    return id;
}
static uint64_t intern(string const& s)
{
    if (is_number(s)) {
        return NUMTAG | (uint64_t)stoull(s);
    }
    return symbol_id(s);
}
static vector<string> split(string const& p)
{
    vector<string> r;
    size_t i = 0;
    while (i < p.size()) {
        if (p[i] == '/') {
            ++i;
            continue;
        }
        size_t j = p.find('/', i);
        if (j == string::npos) {
            j = p.size();
        }
        r.push_back(p.substr(i, j - i));
        i = j;
    }
    return r;
}

static vector<vector<uint64_t>> g_segs;  // interned, per control point

// ---------- selector ----------
struct Seg
{
    enum K
    {
        LIT,
        ANYINT,
        ANY
    } k;
    uint64_t key;
};
static vector<Seg> make_selector(vector<string> const& pat)
{
    vector<Seg> s;
    for (auto& p : pat) {
        if ((p == "\\d+") || (p == "#")) {
            s.push_back({Seg::ANYINT, 0});
        } else if (p == "*") {
            s.push_back({Seg::ANY, 0});
        } else {
            s.push_back({Seg::LIT, intern(p)});
        }
    }
    return s;
}
static bool seg_match(Seg const& s, uint64_t v)
{
    switch (s.k) {
        case Seg::LIT:
            return v == s.key;
        case Seg::ANYINT:
            return (v & NUMTAG) != 0;
        default:
            return true;
    }
}

// ---------- trie ----------
struct Node
{
    unordered_map<uint64_t, uint32_t> kids;
    int32_t leaf = -1;
};
static vector<Node> g_trie;

static void trie_build()
{
    g_trie.clear();
    g_trie.emplace_back();
    for (size_t id = 0; id < g_segs.size(); ++id) {
        uint32_t n = 0;
        for (uint64_t s : g_segs[id]) {
            auto it = g_trie[n].kids.find(s);
            if (it == g_trie[n].kids.end()) {
                uint32_t nn = g_trie.size();
                g_trie.emplace_back();
                g_trie[n].kids[s] = nn;
                n = nn;
            } else {
                n = it->second;
            }
        }
        g_trie[n].leaf = (int32_t)id;
    }
}
static void trie_walk(uint32_t n, vector<Seg> const& sel, size_t d, vector<int32_t>& out)
{
    if (d == sel.size()) {
        if (g_trie[n].leaf >= 0) {
            out.push_back(g_trie[n].leaf);
        }
        return;
    }
    Seg const& s = sel[d];
    if (s.k == Seg::LIT) {
        auto it = g_trie[n].kids.find(s.key);
        if (it != g_trie[n].kids.end()) {
            trie_walk(it->second, sel, d + 1, out);
        }
    } else {
        for (auto& kv : g_trie[n].kids) {
            if (seg_match(s, kv.first)) {
                trie_walk(kv.second, sel, d + 1, out);
            }
        }
    }
}

namespace cp = statusbar::controlplane;

// ---------- timing ----------
static int const REPS = 200;

// Milliseconds taken by `reps` calls of `body`.
template <typename Body>
static double time_reps(int reps, Body body)
{
    auto const t0 = Clock::now();
    for (int r = 0; r < reps; ++r) {
        body();
    }
    return ms(t0, Clock::now());
}

// ---------- setup ----------

// The interned segments of one path.
static vector<uint64_t> interned_segments(string const& path)
{
    vector<uint64_t> v;
    for (auto& s : split(path)) {
        v.push_back(intern(s));
    }
    return v;
}

// Intern every path's segments and build the reference trie over them.
static void build_reference_index()
{
    g_segs.reserve(g_paths.size());
    for (auto& p : g_paths) {
        g_segs.push_back(interned_segments(p));
    }
    trie_build();
}

// The address map as in ControlPlane: std::map<string, id>.
static map<string, uint32_t> build_address_map()
{
    map<string, uint32_t> addr_map;
    for (size_t i = 0; i < g_paths.size(); ++i) {
        addr_map[g_paths[i]] = (uint32_t)i;
    }
    return addr_map;
}

// True for a path of the form /input/<n>/gain, the paths every bench selects.
static bool is_input_gain_path(string const& p)
{
    return (p.rfind("/input/", 0) == 0) && (p.size() > 5) && (p.compare(p.size() - 5, 5, "/gain") == 0) &&
        (count(p.begin(), p.end(), '/') == 3);
}

// How many paths every bench should select.
static size_t count_expected_matches()
{
    size_t expect = 0;
    for (auto& p : g_paths) {
        if (is_input_gain_path(p)) {
            ++expect;
        }
    }
    return expect;
}

// Build the address space and the reference index, and print their sizes.
// Returns how many paths every bench should select.
static size_t prepare_address_space()
{
    build_paths();
    build_reference_index();
    printf("control points: %zu\n", g_paths.size());
    size_t const expect = count_expected_matches();
    printf("expected matches: %zu\n\n", expect);
    return expect;
}

// ---------- reference benches ----------

// A0. std::regex construction cost
static void bench_regex_construction(string const& rx_pat)
{
    double const t = time_reps(REPS, [&] {
        regex re(rx_pat);
        (void)re;
    });
    printf("A0 std::regex construction        %8.1f us/op\n", t * 1000.0 / REPS);
}

// The ids of the addresses that match `re` (ControlPlane's getAddressesForRegex).
static set<uint32_t> regex_scan(map<string, uint32_t> const& addr_map, regex const& re)
{
    set<uint32_t> out;
    for (auto& kv : addr_map) {
        if (regex_match(kv.first, re)) {
            out.insert(kv.second);
        }
    }
    return out;
}

// A1. std::regex full scan
static void bench_regex_scan(map<string, uint32_t> const& addr_map, string const& rx_pat)
{
    regex re(rx_pat);
    size_t hits = 0;
    double const t = time_reps(REPS, [&] { hits = regex_scan(addr_map, re).size(); });
    printf("A1 std::regex scan over map       %8.1f us/op  (%zu hits)\n", t * 1000.0 / REPS, hits);
}

// A. both std::regex benches
static void run_regex_benches(map<string, uint32_t> const& addr_map)
{
    string const rx_pat = "/input/\\d+/gain";
    bench_regex_construction(rx_pat);
    bench_regex_scan(addr_map, rx_pat);
}

// True when the interned segments `sv` are exactly what `sel` selects.
static bool selector_matches(vector<Seg> const& sel, vector<uint64_t> const& sv)
{
    if (sv.size() != sel.size()) {
        return false;
    }
    for (size_t d = 0; d < sel.size(); ++d) {
        if (!seg_match(sel[d], sv[d])) {
            return false;
        }
    }
    return true;
}

// The ids of the control points `sel` selects, by a scan over all of them.
static vector<int32_t> linear_scan(vector<Seg> const& sel)
{
    vector<int32_t> out;
    for (size_t i = 0; i < g_segs.size(); ++i) {
        if (selector_matches(sel, g_segs[i])) {
            out.push_back((int32_t)i);
        }
    }
    return out;
}

// B. precompiled selector, linear scan over interned segments
static void bench_linear_scan(vector<Seg> const& sel)
{
    size_t hits = 0;
    double const t = time_reps(REPS, [&] { hits = linear_scan(sel).size(); });
    printf("B  selector linear scan           %8.1f us/op  (%zu hits)\n", t * 1000.0 / REPS, hits);
}

// C. trie walk
static void bench_trie_walk(vector<Seg> const& sel)
{
    size_t hits = 0;
    double const t = time_reps(REPS, [&] {
        vector<int32_t> out;
        trie_walk(0, sel, 0, out);
        hits = out.size();
    });
    printf("C  trie walk                      %8.1f us/op  (%zu hits)\n", t * 1000.0 / REPS, hits);
}

// B and C. both benches over the precompiled selector
static void run_selector_benches()
{
    auto const sel = make_selector({"input", "\\d+", "gain"});
    bench_linear_scan(sel);
    bench_trie_walk(sel);
}

// E1. single point lookup for reference
static void bench_map_point_lookup(map<string, uint32_t> const& addr_map)
{
    string const one = "/input/137/gain";
    uint32_t volatile sink = 0;
    double const t = time_reps(REPS * 50, [&] { sink += addr_map.find(one)->second; });
    printf("\nE1 std::map<string> point lookup  %8.0f ns/op\n", t * 1e6 / (REPS * 50));
}

// A to E. every bench that does not use the real PathAdaptor
static void run_reference_benches()
{
    auto const addr_map = build_address_map();
    run_regex_benches(addr_map);
    run_selector_benches();
    bench_map_point_lookup(addr_map);
}

// ---------- the real PathAdaptor ----------

// What one pattern resolve cost and how many control points it selected.
struct PatternResult
{
    double us_per_op = 0;
    size_t hits = 0;
};

// The real PathAdaptor over every path.
static auto build_path_adaptor()
{
    cp::PathAdaptorBuilder builder(g_paths.size());
    for (size_t i = 0; i < g_paths.size(); ++i) {
        builder.map(g_paths[i], (cp::ControlPointId)i);
    }
    return builder.build();
}

// The trie walk to a Selector.
template <typename Adaptor>
static PatternResult bench_resolve_pattern(Adaptor const& adaptor)
{
    PatternResult result;
    double const t = time_reps(REPS, [&] { result.hits = adaptor.resolve_pattern("/input/#/gain").count(); });
    result.us_per_op = t * 1000.0 / REPS;
    return result;
}

// Nanoseconds for one point lookup.
template <typename Adaptor>
static double bench_point_resolve(Adaptor const& adaptor)
{
    uint32_t volatile sink = 0;
    double const t = time_reps(REPS * 50, [&] { sink += *adaptor.resolve("/input/137/gain"); });
    return t * 1e6 / (REPS * 50);
}

// F. the real PathAdaptor: trie walk to a Selector, and point lookup
static PatternResult bench_path_adaptor()
{
    auto const adaptor = build_path_adaptor();
    PatternResult const result = bench_resolve_pattern(adaptor);
    double const point_ns = bench_point_resolve(adaptor);
    printf("\nF  PathAdaptor resolve_pattern    %8.1f us/op  (%zu hits)\n", result.us_per_op, result.hits);
    printf("   PathAdaptor point resolve      %8.0f ns/op\n", point_ns);
    return result;
}

// ---------- the checks ----------

// The exit code for the speed bound that --check asks for.
static int speed_check([[maybe_unused]] double pattern_us)
{
#ifdef NDEBUG
    if (pattern_us > 10.0) {
        printf("CHECK FAIL: resolve_pattern %.1f us/op exceeds the 10 us acceptance bound\n", pattern_us);
        return 1;
    }
    printf("CHECK OK\n");
#else
    printf("CHECK SKIPPED (unoptimized build)\n");
#endif
    return 0;
}

// The tool's exit code: 1 when the real PathAdaptor selected the wrong number
// of control points or, with `check`, took too long.
static int exit_code_for(PatternResult const& real, size_t expect, bool check)
{
    if (real.hits != expect) {
        printf("CHECK FAIL: PathAdaptor found %zu hits, expected %zu\n", real.hits, expect);
        return 1;
    }
    if (check) {
        return speed_check(real.us_per_op);
    }
    return 0;
}

// ---------- main ----------
int main(int argc, char** argv)
{
    bool const check = (argc > 1) && (string(argv[1]) == "--check");
    size_t const expect = prepare_address_space();
    run_reference_benches();
    PatternResult const real = bench_path_adaptor();
    return exit_code_for(real, expect, check);
}
