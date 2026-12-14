// SPDX-License-Identifier: MIT
// Copyright (c) 2026 A'rpi - part of jpeg-nitro (https://github.com/gereoffy/jpeg-nitro)
//
// nitroosm: OpenStreetMap XML maps (see nitroosm.h)
#include "nitroosm.h"
#include "nitro_draw.h"
#include "nitro_font.h"
#include "nitro_num.h"   // (nn_strtod: coordinates read the same in every locale)

#include <libxml/parser.h>
#include <plutovg.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

// ---- the document ----

// A place as OpenStreetMap keeps it: whole 1e-7 degrees. Degrees only where it is projected or a box is measured.
struct LatLon {
    int32_t lat, lon;
    double latDeg() const { return lat / 1e7; }
    double lonDeg() const { return lon / 1e7; }
};
// (false: not on the globe, or not a number; decimals past the seventh are rounded away)
static inline bool toLatLon(double lat, double lon, LatLon &p) {
    if (!(fabs(lat) <= 90 && fabs(lon) <= 180)) return false;
    p = {(int32_t)std::llround(lat * 1e7), (int32_t)std::llround(lon * 1e7)};
    return true;
}
struct Pt {
    double x, y;
};

struct Tags {
    std::vector<std::pair<std::string, std::string>> kv;
    const char *get(const char *key) const {
        for (const auto &p : kv)
            if (p.first == key) return p.second.c_str();
        return nullptr;
    }
    bool is(const char *key, const char *value) const {
        const char *v = get(key);
        return v && !strcmp(v, value);
    }
};

// The tag keys the drawing asks for (classify and what it calls, areaNameKind, placeKind, features): of a way's tags
// the reader keeps only these, and of the nodes' tags only the places' (the one kind of node read). Of a city's tags
// most are others - addresses, sources, opening hours: 60 % of Budapest's way tags, and 437 000 of its 439 000 tagged
// nodes are no places - a seventh of the loading and of the memory. A key asked for anywhere must be in this list.
// A relation's tags are all kept: they are few, and whether one has any but its type tells an old-style multipolygon.
bool keptKey(const char *s, size_t n) {
    static constexpr std::string_view keys[] = {"name",     "highway", "building", "landuse", "natural", "leisure",  "amenity", "waterway",
                                                "water",    "layer",   "tunnel",   "bridge",  "service", "surface",  "area",    "covered",
                                                "railway",  "boundary", "admin_level", "place", "type",    "int_name", "name:en", "capital", "population"};
    for (std::string_view k : keys)
        if (k.size() == n && !memcmp(k.data(), s, n)) return true;
    return false;
}

struct Style;
struct Way {
    int64_t id = 0;
    std::vector<int64_t> nds;
    Tags tags;
    // (a PBF's way read on a thread, every node read before it: what it is drawn as and its points, looked up there -
    // features() takes them; early false: features() looks them up)
    mutable std::vector<std::vector<LatLon>> lines;
    const Style *style = nullptr;
    bool early = false;
    Way() = default;
    Way(int64_t id, std::vector<int64_t> nds, Tags tags) : id(id), nds(std::move(nds)), tags(std::move(tags)) {}
};
struct Member {
    char type;   // 'n', 'w', 'r'
    int64_t ref;
    std::string role;
};
struct Relation {
    int64_t id;
    std::vector<Member> members;
    Tags tags;
};

// Values by id in one array, open addressing (linear probing): no allocation for each of them (the 3.9 million nodes of
// a 1 GB export, in an unordered_map, were a fifth of the reading and most of the freeing).
constexpr size_t kAhead = 12;   // (how many lookups ahead a slot is asked for: IdTable::prefetch)
template <class V>
class IdTable {
    struct Slot {
        int64_t id;
        V v;
    };
    static constexpr int64_t kFree = INT64_MIN;   // (an empty slot's id; a value with that id is kept aside)
    std::vector<Slot> slots;                      // (a power of two of them, at most 70 % used)
    size_t used = 0;
    int shift = 64;
    bool hasFreeId = false;
    V freeIdValue{};
    size_t home(int64_t id) const { return (size_t)(((uint64_t)id * 0x9E3779B97F4A7C15ull) >> shift); }
    Slot &slotOf(int64_t id) {   // (its slot, or the empty one it goes in)
        const size_t mask = slots.size() - 1;
        for (size_t i = home(id);; i = (i + 1) & mask)
            if (slots[i].id == id || slots[i].id == kFree) return slots[i];
    }
    void resize(size_t n) {   // (to n slots, a power of two)
        std::vector<Slot> old(n, Slot{kFree, V{}});
        old.swap(slots);
        shift = 64 - __builtin_ctzll(slots.size());
        for (Slot &o : old)
            if (o.id != kFree) slotOf(o.id) = std::move(o);
    }
    void grow() { resize(slots.empty() ? 1024 : 2 * slots.size()); }

public:
    const V *find(int64_t id) const {
        if (id == kFree) return hasFreeId ? &freeIdValue : nullptr;
        if (slots.empty()) return nullptr;
        const size_t mask = slots.size() - 1;
        for (size_t i = home(id);; i = (i + 1) & mask) {
            if (slots[i].id == id) return &slots[i].v;
            if (slots[i].id == kFree) return nullptr;
        }
    }
    bool count(int64_t id) const { return find(id) != nullptr; }
    V &operator[](int64_t id) {   // (a value-initialised one if absent)
        if (id == kFree) return hasFreeId = true, freeIdValue;
        if (10 * (used + 1) > 7 * slots.size()) grow();
        Slot &s = slotOf(id);
        if (s.id == kFree) s.id = id, used++;
        return s.v;
    }
    size_t size() const { return used + hasFreeId; }
    template <class F>
    void each(F f) const {   // (f(id, value) for every one, in no order)
        for (const Slot &s : slots)
            if (s.id != kFree) f(s.id, s.v);
        if (hasFreeId) f(kFree, freeIdValue);
    }
    // Room for n values made at once. Growing there by doubling fills, and places every value again in, tables of twice
    // the last one's size in all: a tenth of a PBF's loading.
    void reserve(size_t n) {
        size_t want = std::max<size_t>(slots.size(), 1024);
        while (10 * n > 7 * want) want *= 2;
        if (want > slots.size()) resize(want);
    }
    // The slot an id will be looked for in, asked from memory ahead of the lookup. The table of a city's nodes is
    // hundreds of megabytes and the hash scatters the ids over it: every lookup waited for memory, one after another;
    // asked for a few ahead, they wait together.
    void prefetch(int64_t id) const {
        if (!slots.empty()) __builtin_prefetch(&slots[home(id)]);
    }
};

// The nodes' places by id. The files give their nodes in ascending id order - a PBF in blocks of 8000 - so they are
// kept as they come, in runs, each run two arrays of its own (ids, places): nothing is placed again or left empty
// (the one hash table of them all, made for the file's size, was 1.4 to 2.8 times its data: a city's 400 MB for 145),
// and a thread can make a block's run by itself (readPbf). An id is found by two binary searches, the run by its first
// id and the id in the run: 53 ns against the hash table's 15. But a way's next node is most often the next id or one
// of the same run (four of five), so the last one found is tried first: 35 ns, and a load takes as long as before.
// A file whose nodes are not in order (an Overpass answer sorted by place, nodes written on the ways): at the first id
// that does not come above the ones before, they all go into a hash table, made for the file's size as before.
class NodeRuns {
    struct Run {
        std::vector<int64_t> ids;   // (ascending)
        std::vector<LatLon> pos;
    };
    static constexpr size_t kRun = 8192;      // (a run's nodes at most, where no block says how many come)
    std::vector<Run> runs;                    // (ascending too: a run's ids are all above those of the run before)
    std::vector<int64_t> firsts;              // (each run's first id: the run is looked for among these)
    IdTable<LatLon> hash;                     // (all of them, once an id came out of order)
    int64_t maxId = INT64_MIN;                // (the runs' last id)
    size_t used = 0, room = kRun, expected = 0;
    bool fresh = true, hashed = false;        // (fresh: the next node starts a run)
    mutable size_t lastRun = 0, lastAt = 0;   // (where the last one was found)

    // the last of n ascending ids (n > 0) that is not above id, the first if they all are: no branch to guess
    static const int64_t *floorOf(const int64_t *b, size_t n, int64_t id) {
        while (n > 1) {
            const size_t half = n / 2;
            b = b[half] <= id ? b + half : b;
            n -= half;
        }
        return b;
    }
    const LatLon *inRuns(int64_t id, size_t &lastRun, size_t &lastAt) const {
        if (runs.empty()) return nullptr;
        const Run &l = runs[lastRun];
        const size_t n = l.ids.size();
        if (lastAt + 1 < n && l.ids[lastAt + 1] == id) return &l.pos[++lastAt];
        if (lastAt && l.ids[lastAt - 1] == id) return &l.pos[--lastAt];
        size_t at = lastRun;   // (in the same run still? Then the run is not looked for)
        if (id < l.ids[0] || id > l.ids[n - 1]) at = (size_t)(floorOf(firsts.data(), firsts.size(), id) - firsts.data());
        const Run &r = runs[at];
        const int64_t *b = floorOf(r.ids.data(), r.ids.size(), id);
        if (*b != id) return nullptr;
        lastRun = at, lastAt = (size_t)(b - r.ids.data());
        return &r.pos[lastAt];
    }
    const LatLon *inRuns(int64_t id) const { return inRuns(id, lastRun, lastAt); }
    void toHash() {   // (the runs into the hash table, in their order: of an id twice the later place stays)
        hash.reserve(std::max(expected, used));
        for (Run &r : runs) {
            for (size_t j = 0; j < r.ids.size(); j++) hash[r.ids[j]] = r.pos[j];
            std::vector<int64_t>().swap(r.ids), std::vector<LatLon>().swap(r.pos);
        }
        runs.clear(), firsts.clear();
        hashed = true;
    }

public:
    void expect(size_t n) { expected = n; }   // (about as many will come: the hash table's size, if it comes to one)
    // (a block of n nodes comes: a run of its own, made that large at once)
    void newRun(size_t n) { fresh = true, room = std::max<size_t>(1, std::min(n, kRun)); }
    // (not for two threads at once: it remembers where the last one was found)
    const LatLon *find(int64_t id) const { return hashed ? hash.find(id) : inRuns(id); }
    // (for threads looking at once, none writing: each with its own place of its last find)
    struct Last {
        size_t run = 0, at = 0;
    };
    const LatLon *find(int64_t id, Last &last) const { return hashed ? hash.find(id) : inRuns(id, last.run, last.at); }
    bool count(int64_t id) const { return find(id) != nullptr; }
    LatLon &operator[](int64_t id) {   // (a value-initialised one if absent)
        if (!hashed) {
            if (id > maxId) {
                if (fresh || runs.back().ids.size() >= kRun) {
                    runs.emplace_back(), firsts.push_back(id);
                    runs.back().ids.reserve(room), runs.back().pos.reserve(room);
                    fresh = false;
                }
                Run &r = runs.back();
                r.ids.push_back(id), r.pos.emplace_back();
                maxId = id, used++;
                return r.pos.back();
            }
            if (const LatLon *q = inRuns(id)) return const_cast<LatLon &>(*q);   // (a node written twice)
            toHash();
        }
        return hash[id];
    }
    // Another's nodes, read after these: its runs as they are where they all come above every id here (a file's
    // blocks in order), node by node otherwise - as if read in turn, the later one of an id stays.
    void take(NodeRuns &&o) {
        if (!o.hashed && o.runs.empty()) return;
        if (!hashed && !o.hashed && o.runs.front().ids.front() > maxId) {
            for (Run &r : o.runs) {
                firsts.push_back(r.ids.front()), used += r.ids.size();
                runs.push_back(std::move(r));
            }
            maxId = runs.back().ids.back(), fresh = true;
            return;
        }
        if (o.hashed) o.hash.each([&](int64_t id, const LatLon &q) { (*this)[id] = q; });
        else
            for (const Run &r : o.runs)
                for (size_t j = 0; j < r.ids.size(); j++) {
                    if (hashed && j + kAhead < r.ids.size()) hash.prefetch(r.ids[j + kAhead]);
                    (*this)[r.ids[j]] = r.pos[j];
                }
    }
    size_t size() const { return hashed ? hash.size() : used; }
    void prefetch(int64_t id) const {   // (only a hash table's slots wait for memory)
        if (hashed) hash.prefetch(id);
    }
};

struct Doc;
void addBounds(Doc &doc, double s, double w, double n, double e);

struct Doc {
    NodeRuns nodes;
    std::unordered_map<int64_t, Tags> nodeTags;   // (the places among the nodes: the only nodes whose tags are read)
    std::vector<Way> ways;
    IdTable<size_t> wayIndex;
    std::vector<Relation> rels;
    bool piece = false;   // (a block's ways in a thread's hands: no index of them, readPbf makes the one index)
    bool stale = false;   // (a node came after ways' points were looked up early: features() looks them all up)
    bool hasBounds = false;
    double minlat = 0, minlon = 0, maxlat = 0, maxlon = 0;   // (the union of the <bounds>)
    size_t xmlBytes = 0;                                     // (the XML read: a gzip'd file's unpacked size)
};

// ---- reading: libxml2's SAX2 callbacks over the file in pieces (no tree: a 1 GB export's tree took 17 GB) ----

// a <bounds> (or a PBF header's bbox) added to the page: their union
void addBounds(Doc &doc, double s, double w, double n, double e) {
    if (!(s < n && w < e)) return;   // (empty, or across the date line: not a page)
    s = std::max(s, -90.0), n = std::min(n, 90.0), w = std::max(w, -180.0), e = std::min(e, 180.0);
    if (!doc.hasBounds) doc.minlat = s, doc.minlon = w, doc.maxlat = n, doc.maxlon = e;
    else {
        doc.minlat = std::min(doc.minlat, s), doc.minlon = std::min(doc.minlon, w);
        doc.maxlat = std::max(doc.maxlat, n), doc.maxlon = std::max(doc.maxlon, e);
    }
    doc.hasBounds = true;
}

// the attributes the reader uses and the elements it reads, by name; libxml2 gives every name from its dictionary, where
// these are looked up once: compared by pointer
enum Name { nId, nLat, nLon, nRef, nK, nV, nType, nRole, nAction, nVisible, nMinlat, nMinlon, nMaxlat, nMaxlon, kAttrNames,
            nOsm = kAttrNames, nBounds, nNode, nWay, nRelation, nTag, nNd, nMember, kNames };
const char *const kNameText[kNames] = {"id", "lat", "lon", "ref", "k", "v", "type", "role", "action", "visible", "minlat", "minlon", "maxlat", "maxlon",
                                       "osm", "bounds", "node", "way", "relation", "tag", "nd", "member"};

// an element's attributes, from one pass over what SAX2 gives (five pointers each: local name, prefix, URI, value,
// the value's end): each value's first occurrence
struct Attrs {
    const char *b[kAttrNames] = {}, *e[kAttrNames] = {};
    Attrs(const xmlChar *const *names, const xmlChar **a, int n) {
        for (int i = 0; i < n; i++)
            for (int k = 0; k < kAttrNames; k++)
                if (a[5 * i] == names[k]) {
                    if (!b[k]) b[k] = (const char *)a[5 * i + 3], e[k] = (const char *)a[5 * i + 4];
                    break;
                }
    }
    std::string str(int k) const { return b[k] ? std::string(b[k], e[k]) : std::string(); }   // ("" when absent)
    bool is(int k, const char *text) const {
        size_t n = strlen(text);
        return b[k] && (size_t)(e[k] - b[k]) == n && !memcmp(b[k], text, n);
    }
    bool number(int k, double &out) const {
        if (!b[k]) return false;   // (absent: every <nd> of an ordinary file is asked for its lat)
        size_t n = e[k] - b[k];
        char small[64];
        std::string large;
        const char *t = small;
        if (n < sizeof small) memcpy(small, b[k], n), small[n] = 0;
        else t = (large = str(k)).c_str();
        char *end;
        double v = nn_strtod(t, &end);
        if (!n || end == t || !std::isfinite(v)) return false;
        out = v;
        return true;
    }
    bool id(int k, int64_t &out) const {   // (as strtoll reads it: white space, a sign, digits, clamped)
        const char *p = b[k], *end = e[k];
        if (!p) return false;
        while (p < end && (*p == ' ' || (*p >= '\t' && *p <= '\r'))) p++;
        bool neg = p < end && *p == '-';
        if (p < end && (*p == '-' || *p == '+')) p++;
        const char *digits = p;
        uint64_t v = 0;
        bool over = false;
        for (; p < end && *p >= '0' && *p <= '9'; p++) {
            if (v > (UINT64_MAX - 9) / 10) over = true;
            else v = 10 * v + (uint64_t)(*p - '0');
        }
        if (p == digits) return false;
        const uint64_t limit = neg ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
        if (over || v > limit) v = limit;
        out = neg ? (int64_t)(0 - v) : (int64_t)v;
        return true;
    }
    // JOSM marks what was deleted in it, history and Overpass answers what is gone: neither is drawn
    bool gone() const { return is(nAction, "delete") || is(nVisible, "false"); }
    bool latLon(LatLon &p) const {
        double lat, lon;
        return number(nLat, lat) && number(nLon, lon) && toLatLon(lat, lon, p);
    }
};

// what the callbacks keep while the file goes by: the root's child being read (a node, way or relation) and, in a
// relation, a member way given by its coordinates
struct Reader {
    Doc &doc;
    xmlParserCtxtPtr ctxt = nullptr;
    const xmlChar *names[kNames] = {};   // (kNameText in libxml2's dictionary)
    int depth = 0;                 // (of the element being read: the root 1, its children 2)
    bool osm = false, stopped = false;
    enum { kOther, kNode, kWay, kRelation } top = kOther;
    int64_t id = 0;
    Tags tags;                     // (the element's, and its <nd> refs: kept between elements, copied out at their size)
    std::vector<int64_t> nds;
    Relation rel;
    bool member = false;           // (a <member type="way"> of a way not read before: its <nd lat lon> are its points)
    Way geom;
    // (Overpass's "out geom": a relation's member way as coordinates on the member alone; its points get ids of their
    // own, the same for the same coordinates, so that its pieces still join end to end)
    std::map<std::pair<long long, long long>, int64_t> coordIds;
    int64_t nextId = INT64_MIN + 1;

    explicit Reader(Doc &d) : doc(d) {}
    Tags takeTags() {
        Tags t;
        t.kv.reserve(tags.kv.size());
        for (auto &kv : tags.kv) t.kv.push_back(std::move(kv));
        return t;
    }
    void startTop(const xmlChar *n, const Attrs &a) {
        top = kOther;
        if (n == names[nBounds]) {
            double s, w, nn, e;
            if (a.number(nMinlat, s) && a.number(nMinlon, w) && a.number(nMaxlat, nn) && a.number(nMaxlon, e)) addBounds(doc, s, w, nn, e);
            return;
        }
        if (a.gone() || !a.id(nId, id)) return;
        tags.kv.clear();
        if (n == names[nNode]) {
            LatLon p;
            if (!a.latLon(p)) return;
            doc.nodes[id] = p;
            top = kNode;
        } else if (n == names[nWay]) {
            nds.clear();
            top = kWay;
        } else if (n == names[nRelation]) {
            rel = Relation{id, {}, {}};
            top = kRelation;
        }
    }
    void startChild(const xmlChar *n, const Attrs &a) {
        if (top == kOther) return;
        if (n == names[nTag]) {
            if (top == kRelation || (a.b[nK] && keptKey(a.b[nK], (size_t)(a.e[nK] - a.b[nK])))) tags.kv.emplace_back(a.str(nK), a.str(nV));
            return;
        }
        int64_t ref;
        LatLon p;
        if (top == kWay && n == names[nNd] && a.id(nRef, ref)) {
            nds.push_back(ref);
            if (a.latLon(p) && !doc.nodes.count(ref)) doc.nodes[ref] = p;   // (Overpass's "out geom": no <node>)
        } else if (top == kRelation && n == names[nMember] && a.id(nRef, ref)) {
            char t = a.is(nType, "node") ? 'n' : a.is(nType, "way") ? 'w' : a.is(nType, "relation") ? 'r' : '?';
            rel.members.push_back({t, ref, a.str(nRole)});
            if (t == 'n' && a.latLon(p) && !doc.nodes.count(ref)) doc.nodes[ref] = p;
            if (t == 'w' && !doc.wayIndex.count(ref)) member = true, geom = Way{ref, {}, {}};
        }
    }
    void memberPoint(const xmlChar *n, const Attrs &a) {
        LatLon p;
        if (!member || n != names[nNd] || !a.latLon(p)) return;
        auto key = std::make_pair((long long)p.lat, (long long)p.lon);
        auto it = coordIds.find(key);
        int64_t nid = it != coordIds.end() ? it->second : (coordIds[key] = nextId++);
        doc.nodes[nid] = p;
        geom.nds.push_back(nid);
    }
    void endChild() {
        if (member && geom.nds.size() >= 2) {
            doc.wayIndex[geom.id] = doc.ways.size();
            doc.ways.push_back(std::move(geom));
        }
        member = false;
    }
    void endTop() {
        if (top == kNode && tags.get("place")) doc.nodeTags[id] = takeTags();
        if (top == kWay && !doc.wayIndex.count(id)) {   // (the first of two with one id)
            doc.wayIndex[id] = doc.ways.size();
            doc.ways.push_back(Way{id, std::vector<int64_t>(nds.begin(), nds.end()), takeTags()});
        }
        if (top == kRelation) {
            rel.tags = takeTags();
            doc.rels.push_back(std::move(rel));
        }
        top = kOther;
    }
};

void onStart(void *ctx, const xmlChar *name, const xmlChar *, const xmlChar *, int, const xmlChar **, int nAttrs, int,
             const xmlChar **attrs) {
    Reader &r = *(Reader *)ctx;
    int d = ++r.depth;
    if (d == 1) {
        r.osm = !strcmp((const char *)name, "osm");
        if (!r.osm) r.stopped = true, xmlStopParser(r.ctxt);
        for (int k = 0; k < kNames; k++) r.names[k] = xmlDictLookup(r.ctxt->dict, (const xmlChar *)kNameText[k], -1);
        return;
    }
    if (d > 4) return;
    Attrs a(r.names, attrs, nAttrs);
    if (d == 2) r.startTop(name, a);
    else if (d == 3) r.startChild(name, a);
    else r.memberPoint(name, a);
}
void onEnd(void *ctx, const xmlChar *, const xmlChar *, const xmlChar *) {
    Reader &r = *(Reader *)ctx;
    int d = r.depth--;
    if (d == 3) r.endChild();
    else if (d == 2) r.endTop();
}

// (a file over 2 GB: handed to libxml2 a piece at a time, as it asks for more)
struct Feed {
    const char *p;
    size_t left;
};
int feed(void *ctx, char *buf, int len) {
    Feed &f = *(Feed *)ctx;
    size_t n = std::min(f.left, (size_t)std::max(len, 0));
    memcpy(buf, f.p, n);
    f.p += n, f.left -= n;
    return (int)n;
}

// (a gzip'd file, .osm.gz: unpacked a piece at a time as libxml2 asks for more, never whole; gzip members one after
// another read as one; damage or the file's end ends the input, what unpacked before it is read)
struct GzFeed {
    z_stream z{};
    bool ok = false, done = false;
    const char *p;    // (the input not yet given to zlib)
    size_t left;
    size_t out = 0;   // (unpacked so far)
    GzFeed(const char *data, size_t len) : p(data), left(len) { ok = inflateInit2(&z, 15 + 16) == Z_OK; }
    ~GzFeed() {
        if (ok) inflateEnd(&z);
    }
    void refill() {   // (zlib takes at most 4 GB at once)
        if (z.avail_in || !left) return;
        size_t n = std::min(left, (size_t)1 << 30);
        z.next_in = (Bytef *)p, z.avail_in = (uInt)n;
        p += n, left -= n;
    }
};
int gzFeed(void *ctx, char *buf, int len) {
    GzFeed &g = *(GzFeed *)ctx;
    if (!g.ok || g.done || len <= 0) return 0;
    g.z.next_out = (Bytef *)buf, g.z.avail_out = (uInt)len;
    while (g.z.avail_out == (uInt)len) {   // (until something unpacked, or the end)
        g.refill();
        int rc = inflate(&g.z, Z_NO_FLUSH);
        if (rc == Z_STREAM_END) {
            g.refill();
            // (another member follows: its two first bytes, the second maybe past what zlib was given - a piece
            // ending between them - but there, the file being one block of memory)
            if ((size_t)g.z.avail_in + g.left >= 2 && g.z.next_in[0] == 0x1f && g.z.next_in[1] == 0x8b && inflateReset(&g.z) == Z_OK) continue;
            g.done = true;
        } else if (rc != Z_OK) g.done = true;   // (damaged, or cut off: Z_BUF_ERROR with nothing left to give)
        if (g.done) break;
    }
    int n = len - (int)g.z.avail_out;
    g.out += (size_t)n;
    return n;
}

// ---- reading OpenStreetMap's binary format (.osm.pbf): its blocks one after another into the same tables ----

// protobuf: a message's fields one by one
struct Pb {
    const uint8_t *p, *end;
    bool ok = true;
    Pb(const uint8_t *b, const uint8_t *e) : p(b), end(e) {}
    uint64_t varint() {
        uint64_t v = 0;
        for (int s = 0; s < 64; s += 7) {
            if (p >= end) return ok = false, 0;
            uint8_t b = *p++;
            v |= (uint64_t)(b & 0x7f) << s;
            if (!(b & 0x80)) return v;
        }
        return ok = false, 0;
    }
    bool next(int &field, int &wire) {   // (the next field's number and wire type; false at the end or on damage)
        if (!ok || p >= end) return false;
        uint64_t k = varint();
        field = (int)(k >> 3), wire = (int)(k & 7);
        return ok && field > 0;
    }
    Pb bytes() {   // (a length-delimited field)
        uint64_t n = varint();
        if (!ok || n > (uint64_t)(end - p)) return ok = false, Pb(p, p);
        Pb r(p, p + n);
        p += n;
        return r;
    }
    std::string str() {
        Pb b = bytes();
        return std::string((const char *)b.p, (size_t)(b.end - b.p));
    }
    void skip(int wire) {
        if (wire == 0) varint();
        else if (wire == 2) bytes();
        else if ((wire == 1 || wire == 5) && end - p >= (wire == 1 ? 8 : 4)) p += wire == 1 ? 8 : 4;
        else ok = false;
    }
    void numbers(int wire, std::vector<uint64_t> &out) {   // (a repeated number: packed, or one value)
        if (wire == 0) out.push_back(varint());
        else if (wire != 2) skip(wire);
        else {
            Pb q = bytes();
            while (q.ok && q.p < q.end) out.push_back(q.varint());
            ok = ok && q.ok;
        }
    }
};
int64_t unzigzag(uint64_t v) { return (int64_t)(v >> 1) ^ -(int64_t)(v & 1); }
// a delta added to a running id or coordinate: wrapping, not overflowing, in a damaged file
inline void addDelta(int64_t &sum, uint64_t zigzagged) { sum = (int64_t)((uint64_t)sum + (uint64_t)unzigzag(zigzagged)); }

bool isPbf(const char *data, size_t len) {   // (a BlobHeader first, of type OSMHeader)
    const uint8_t *p = (const uint8_t *)data;
    return len >= 15 && !p[0] && !p[1] && p[4] == 0x0a && p[5] == 9 && !memcmp(p + 6, "OSMHeader", 9);
}

// A block's coordinates (nanodegrees: offset + granularity * value) and strings.
struct PbfBlock {
    std::vector<std::pair<const char *, size_t>> strings;
    std::vector<uint8_t> key;   // (of each string: 1 a key the drawing asks for (keptKey), 2 "place"; 0 not kept)
    int64_t granularity = 100, latOffset = 0, lonOffset = 0;
    std::vector<uint64_t> a, b, c, d, e;   // (the packed arrays of an element, kept between elements)
    // whole 1e-7 degrees, as the XML's 7 decimals give (a PBF draws as its XML); a finer granularity is rounded to that
    bool latLon(int64_t lat, int64_t lon, LatLon &p) const {
        int64_t y, x;
        if (__builtin_mul_overflow(granularity, lat, &y) || __builtin_add_overflow(y, latOffset, &y) ||
            __builtin_mul_overflow(granularity, lon, &x) || __builtin_add_overflow(x, lonOffset, &x))
            return false;
        if (y < -90000000000LL || y > 90000000000LL || x < -180000000000LL || x > 180000000000LL) return false;
        p = {(int32_t)((y + (y < 0 ? -50 : 50)) / 100), (int32_t)((x + (x < 0 ? -50 : 50)) / 100)};
        return true;
    }
    std::string string(uint64_t i) const { return i < strings.size() ? std::string(strings[i].first, strings[i].second) : std::string(); }
    uint8_t keyOf(uint64_t i) const { return i < key.size() ? key[i] : 0; }
    void tags(const std::vector<uint64_t> &keys, const std::vector<uint64_t> &vals, Tags &t, bool all = false) const {   // (the kept ones)
        t.kv.clear();
        for (size_t i = 0; i < keys.size() && i < vals.size(); i++)
            if (all || keyOf(keys[i])) t.kv.emplace_back(string(keys[i]), string(vals[i]));
    }
};
bool visibleIn(Pb info) {   // (an Info's visible: false only in a history file's deleted versions)
    int f, w;
    bool v = true;
    while (info.next(f, w))
        if (f == 6 && w == 0) v = info.varint() != 0;
        else info.skip(w);
    return v;
}

void pbfNode(Pb m, PbfBlock &k, Doc &doc) {
    int f, w;
    int64_t id = 0;
    uint64_t lat = 0, lon = 0;
    bool visible = true;
    k.a.clear(), k.b.clear();
    while (m.next(f, w)) {
        if (f == 1 && w == 0) id = unzigzag(m.varint());
        else if (f == 2) m.numbers(w, k.a);
        else if (f == 3) m.numbers(w, k.b);
        else if (f == 4 && w == 2) visible = visibleIn(m.bytes());
        else if (f == 8 && w == 0) lat = m.varint();
        else if (f == 9 && w == 0) lon = m.varint();
        else m.skip(w);
    }
    LatLon p;
    if (!m.ok || !visible || !k.latLon(unzigzag(lat), unzigzag(lon), p)) return;
    doc.nodes[id] = p;
    if (k.a.empty()) return;
    Tags t;
    k.tags(k.a, k.b, t);
    if (t.get("place")) doc.nodeTags[id] = std::move(t);
}
void pbfDense(Pb m, PbfBlock &k, Doc &doc) {   // (ids, coordinates as deltas; tags as key, value, ..., 0 for each)
    int f, w;
    k.a.clear(), k.b.clear(), k.c.clear(), k.d.clear(), k.e.clear();
    while (m.next(f, w)) {
        if (f == 1) m.numbers(w, k.a);
        else if (f == 8) m.numbers(w, k.b);
        else if (f == 9) m.numbers(w, k.c);
        else if (f == 10) m.numbers(w, k.d);
        else if (f == 5 && w == 2) {
            Pb info = m.bytes();
            int g, v;
            while (info.next(g, v))
                if (g == 6) info.numbers(v, k.e);
                else info.skip(v);
        } else m.skip(w);
    }
    int64_t id = 0, lat = 0, lon = 0;
    size_t kv = 0, n = std::min(k.a.size(), std::min(k.b.size(), k.c.size()));
    for (size_t i = 0; i < n; i++) addDelta(id, k.a[i]), k.a[i] = (uint64_t)id;   // (the ids first: their slots asked for ahead)
    doc.nodes.newRun(n);
    for (size_t i = 0; i < n; i++) {
        if (i + kAhead < n) doc.nodes.prefetch((int64_t)k.a[i + kAhead]);
        id = (int64_t)k.a[i], addDelta(lat, k.b[i]), addDelta(lon, k.c[i]);
        Tags t;
        size_t end = kv;   // (its tags' end; a place's are kept)
        bool place = false;
        for (; end + 1 < k.d.size() && k.d[end]; end += 2) place = place || k.keyOf(k.d[end]) == 2;
        for (; place && kv < end; kv += 2)
            if (k.keyOf(k.d[kv])) t.kv.emplace_back(k.string(k.d[kv]), k.string(k.d[kv + 1]));
        kv = end + 1;   // (past its 0)
        LatLon p;
        if ((i < k.e.size() && !k.e[i]) || !k.latLon(lat, lon, p)) continue;
        doc.nodes[id] = p;
        if (!t.kv.empty()) doc.nodeTags[id] = std::move(t);
    }
}
void pbfWay(Pb m, PbfBlock &k, Doc &doc) {
    int f, w;
    int64_t id = 0;
    bool visible = true;
    k.a.clear(), k.b.clear(), k.c.clear(), k.d.clear(), k.e.clear();
    while (m.next(f, w)) {
        if (f == 1 && w == 0) id = (int64_t)m.varint();
        else if (f == 2) m.numbers(w, k.a);
        else if (f == 3) m.numbers(w, k.b);
        else if (f == 4 && w == 2) visible = visibleIn(m.bytes());
        else if (f == 8) m.numbers(w, k.c);
        else if (f == 9) m.numbers(w, k.d);    // (LocationsOnWays: the nodes' coordinates on the way)
        else if (f == 10) m.numbers(w, k.e);
        else m.skip(w);
    }
    if (!m.ok || !visible) return;
    std::vector<int64_t> nds(k.c.size());
    int64_t ref = 0, lat = 0, lon = 0;
    for (size_t i = 0; i < k.c.size(); i++) {
        addDelta(ref, k.c[i]);
        nds[i] = ref;
        if (i >= k.d.size() || i >= k.e.size()) continue;
        addDelta(lat, k.d[i]), addDelta(lon, k.e[i]);
        LatLon p;
        if (k.latLon(lat, lon, p) && !doc.nodes.count(ref)) doc.nodes[ref] = p;
    }
    if (!doc.piece && doc.wayIndex.count(id)) return;   // (the first of two with one id)
    Way way{id, std::move(nds), {}};
    k.tags(k.a, k.b, way.tags);
    if (!doc.piece) doc.wayIndex[id] = doc.ways.size();
    doc.ways.push_back(std::move(way));
}
void pbfRelation(Pb m, PbfBlock &k, Doc &doc) {
    int f, w;
    int64_t id = 0;
    bool visible = true;
    k.a.clear(), k.b.clear(), k.c.clear(), k.d.clear(), k.e.clear();
    while (m.next(f, w)) {
        if (f == 1 && w == 0) id = (int64_t)m.varint();
        else if (f == 2) m.numbers(w, k.a);
        else if (f == 3) m.numbers(w, k.b);
        else if (f == 4 && w == 2) visible = visibleIn(m.bytes());
        else if (f == 8) m.numbers(w, k.c);    // (roles, as strings)
        else if (f == 9) m.numbers(w, k.d);    // (member ids, deltas)
        else if (f == 10) m.numbers(w, k.e);   // (their types: node, way, relation)
        else m.skip(w);
    }
    if (!m.ok || !visible) return;
    Relation rel{id, {}, {}};
    int64_t ref = 0;
    size_t n = std::min(k.c.size(), std::min(k.d.size(), k.e.size()));
    rel.members.reserve(n);
    for (size_t i = 0; i < n; i++) {
        addDelta(ref, k.d[i]);
        rel.members.push_back({k.e[i] == 0 ? 'n' : k.e[i] == 1 ? 'w' : k.e[i] == 2 ? 'r' : '?', ref, k.string(k.c[i])});
    }
    k.tags(k.a, k.b, rel.tags, true);
    doc.rels.push_back(std::move(rel));
}
// a PrimitiveBlock: its string table and coordinate scale (read first: they may follow the groups), then its groups
bool pbfData(Pb m, PbfBlock &k, Doc &doc) {
    int f, w;
    std::vector<Pb> groups;
    k.strings.clear(), k.granularity = 100, k.latOffset = k.lonOffset = 0;
    while (m.next(f, w)) {
        if (f == 1 && w == 2) {
            Pb st = m.bytes();
            int g, v;
            while (st.next(g, v))
                if (g == 1 && v == 2) {
                    Pb b = st.bytes();
                    k.strings.emplace_back((const char *)b.p, (size_t)(b.end - b.p));
                } else st.skip(v);
            if (!st.ok) return false;
        } else if (f == 2 && w == 2) groups.push_back(m.bytes());
        else if (f == 17 && w == 0) k.granularity = (int32_t)m.varint();
        else if (f == 19 && w == 0) k.latOffset = (int64_t)m.varint();
        else if (f == 20 && w == 0) k.lonOffset = (int64_t)m.varint();
        else m.skip(w);
    }
    if (!m.ok || k.granularity <= 0) return false;
    k.key.assign(k.strings.size(), 0);
    for (size_t i = 0; i < k.strings.size(); i++)
        if (keptKey(k.strings[i].first, k.strings[i].second)) k.key[i] = k.strings[i].second == 5 && !memcmp(k.strings[i].first, "place", 5) ? 2 : 1;
    for (Pb g : groups) {
        while (g.next(f, w)) {
            if (f == 1 && w == 2) pbfNode(g.bytes(), k, doc);
            else if (f == 2 && w == 2) pbfDense(g.bytes(), k, doc);
            else if (f == 3 && w == 2) pbfWay(g.bytes(), k, doc);
            else if (f == 4 && w == 2) pbfRelation(g.bytes(), k, doc);
            else g.skip(w);   // (changesets)
        }
        if (!g.ok) return false;
    }
    return true;
}
// the HeaderBlock: its bbox the page; false if it needs what this reader does not do (a history file's versions)
bool pbfHeader(Pb m, Doc &doc) {
    int f, w;
    while (m.next(f, w)) {
        if (f == 1 && w == 2) {
            Pb b = m.bytes();
            int g, v;
            int64_t box[5] = {};
            while (b.next(g, v))
                if (g >= 1 && g <= 4 && v == 0) box[g] = unzigzag(b.varint());
                else b.skip(v);
            if (b.ok) addBounds(doc, (double)box[4] / 1e9, (double)box[1] / 1e9, (double)box[3] / 1e9, (double)box[2] / 1e9);
        } else if (f == 4 && w == 2) {
            std::string need = m.str();
            if (need != "OsmSchema-V0.6" && need != "DenseNodes") return false;
        } else m.skip(w);
    }
    return m.ok;
}
constexpr uint64_t kPbfBlockMax = (uint64_t)64 << 20;   // (a block unpacked, at most: the format's are 32 MB)
// a Blob's data unpacked (raw, zlib, zstd) into buf, or where it is; false if damaged or packed another way
bool pbfBlob(Pb m, std::vector<uint8_t> &buf, Pb &out) {
    int f, w;
    uint64_t size = 0;
    Pb zlibData(nullptr, nullptr), zstdData(nullptr, nullptr);
    bool zl = false, zs = false;
    while (m.next(f, w)) {
        if (f == 1 && w == 2) return out = m.bytes(), m.ok;
        if (f == 2 && w == 0) size = m.varint();
        else if (f == 3 && w == 2) zlibData = m.bytes(), zl = true;
        else if (f == 7 && w == 2) zstdData = m.bytes(), zs = true;
        else m.skip(w);
    }
    if (!m.ok || (!zl && !zs) || size > kPbfBlockMax) return false;
    buf.resize(size);
    if (zl) {
        uLongf n = (uLongf)size;
        if (uncompress(buf.data(), &n, zlibData.p, (uLong)(zlibData.end - zlibData.p)) != Z_OK || n != size) return false;
    } else {
        size_t n = ZSTD_decompress(buf.data(), size, zstdData.p, (size_t)(zstdData.end - zstdData.p));
        if (ZSTD_isError(n) || n != size) return false;
    }
    out = Pb(buf.data(), buf.data() + size);
    return true;
}

// a Blob's size unpacked as it states it: the memory unpacking it takes (0: not packed, or damaged)
size_t pbfBlobSize(Pb m) {
    int f, w;
    uint64_t size = 0;
    while (m.next(f, w)) {
        if (f == 1 && w == 2) return 0;
        if (f == 2 && w == 0) size = m.varint();
        else m.skip(w);
    }
    return m.ok ? (size_t)std::min(size, kPbfBlockMax) : 0;
}
// a PrimitiveBlock of nodes alone (dense or plain)? One with a way or a relation in it is read in the file's order.
bool pbfOnlyNodes(Pb m) {
    int f, w;
    bool any = false;
    while (m.next(f, w)) {
        if (f == 2 && w == 2) {
            Pb g = m.bytes();
            int a, b;
            while (g.next(a, b)) {
                if (a == 3 || a == 4) return false;
                any = any || ((a == 1 || a == 2) && b == 2);
                g.skip(b);
            }
            if (!g.ok) return false;
        } else m.skip(w);
    }
    return m.ok && any;
}
// a PrimitiveBlock of ways and relations alone, sound as far as its groups go?
bool pbfOnlyWays(Pb m) {
    int f, w;
    bool any = false;
    while (m.next(f, w)) {
        if (f == 2 && w == 2) {
            Pb g = m.bytes();
            int a, b;
            while (g.next(a, b)) {
                if (a == 1 || a == 2) return false;
                any = any || ((a == 3 || a == 4) && b == 2);
                g.skip(b);
            }
            if (!g.ok) return false;
        } else m.skip(w);
    }
    return m.ok && any;
}
std::atomic<int> gThreads{0};   // (nitroosm_set_threads)
// A block of the file in a thread's hands (readPbf).
struct PbfPiece {
    std::vector<uint8_t> buf;   // (its data unpacked, where it was packed)
    Pb block{nullptr, nullptr};
    std::unique_ptr<Doc> nodes;   // (of a block of nodes alone: what the thread read of it; read: all of it)
    std::unique_ptr<Doc> ways;    // (of a block of ways and relations alone, read after the nodes: those, the ways'
                                  // points looked up; waysRead: all of it. None: readPbf reads the block itself)
    bool ok = false, read = false, threw = false, onlyWays = false, waysRead = false;
};
void earlyPoints(const Doc &all, Doc &piece);   // (below, where what a way is drawn as is known)
// A block unpacked and, if it holds nodes alone, read - into a document of its own, which readPbf takes in the file's
// order. Any thread's: it touches the piece alone, and throws nothing (a thread has nobody to catch it).
void pbfPiece(Pb blob, PbfPiece &q) {
    try {
        if (!pbfBlob(blob, q.buf, q.block)) return;
        q.ok = true;
        if (!pbfOnlyNodes(q.block)) {
            q.onlyWays = pbfOnlyWays(q.block);
            return;
        }
        PbfBlock k;
        q.nodes.reset(new Doc);
        q.read = pbfData(q.block, k, *q.nodes);
    } catch (...) {
        q.threw = true;
    }
}
// A block of ways and relations read into a document of its own, and each drawn way's points looked up among all
// the nodes read so far (nobody writes those meanwhile). Any thread's. A way that carries its nodes' places
// (LocationsOnWays) writes nodes: such a block is left to readPbf.
void pbfWays(PbfPiece &q, const Doc &all) {
    try {
        PbfBlock k;
        q.ways.reset(new Doc);
        q.ways->piece = true;
        q.waysRead = pbfData(q.block, k, *q.ways);
        if (q.ways->nodes.size()) q.ways.reset();
        else earlyPoints(all, *q.ways);
    } catch (...) {
        q.threw = true;
    }
}

// The elements of a PBF file: a 4-byte big-endian length, a BlobHeader (the blob's type and size), the Blob, again
// and again. false: not one (its first blob is no OSMHeader, or the header needs what is not read). A damaged or
// cut-off file: the blocks before the damage.
// The data blocks stand each by itself (its own strings, its own running ids), so a window of them at a time goes to
// threads (started for the window, as nitrocdr's for a document's pictures): each block is unpacked there, and the
// blocks of nodes alone - three of four in an extract - are read there too. The window is then taken in the file's
// order: the nodes' runs as they are; the blocks of ways and relations after them go to the threads again, which
// read them and look up each drawn way's points at once (every node of a sorted file is read by then; of a file
// with a node after a way, features() looks the points up at the end, as it does for an XML's), and are added one
// after another, as their order in the document is the file's.
bool readPbf(const char *data, size_t len, Doc &doc) {
    const uint8_t *p = (const uint8_t *)data, *end = p + len;
    std::vector<Pb> blobs;   // (the data blocks' blobs, in the file's order)
    size_t unpacked = 0;
    bool header = false;
    // (about as many nodes as the file holds - one for every 9 to 12 bytes of Geofabrik's and BBBike's extracts: the
    // size of their hash table, made at once, if they turn out not to be in id order)
    doc.nodes.expect(len / 10);
    while (end - p >= 4) {
        uint32_t hl = (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
        p += 4;
        if (hl > 65536 || hl > (size_t)(end - p)) break;
        Pb h(p, p + hl);
        p += hl;
        std::string type;
        uint64_t size = 0;
        int f, w;
        while (h.next(f, w))
            if (f == 1 && w == 2) type = h.str();
            else if (f == 3 && w == 0) size = h.varint();
            else h.skip(w);
        if (!h.ok || size > (uint64_t)(end - p)) break;
        Pb blob(p, p + size);
        p += size;
        if (!header) {
            std::vector<uint8_t> buf;
            Pb block(nullptr, nullptr);
            if (type != "OSMHeader" || !pbfBlob(blob, buf, block) || !pbfHeader(block, doc)) return false;
            header = true;
            unpacked += (size_t)(block.end - block.p);
        } else if (type == "OSMData") blobs.push_back(blob);   // (another kind: skipped, as the format says)
    }
    // (the threads: as many as -j allows, else the CPU's, eight at most. A window: eight blocks a thread, and no more
    // than one block's limit of unpacked data in all - a file of blocks that unpack to the limit takes the memory it
    // took read one by one)
    size_t threads = (size_t)gThreads.load();
    if (!threads) threads = std::min(8u, std::max(1u, std::thread::hardware_concurrency()));
    const size_t most = 8 * threads;
    PbfBlock k;
    bool good = true, early = false;   // (early: some ways' points were looked up already)
    // body(0 .. count - 1) on the threads, this one among them
    auto spread = [threads](size_t count, auto &&body) {
        std::atomic<size_t> next{0};
        auto work = [&] {   // (each thread takes the next one)
            for (size_t i; (i = next++) < count;) body(i);
        };
        std::vector<std::thread> pool;
        pool.reserve(std::min(threads, count));
        try {
            for (size_t t = 1; t < std::min(threads, count); t++) pool.emplace_back(work);
        } catch (...) {   // (no more threads to be had: the ones started and this one do it)
        }
        work();
        for (std::thread &t : pool) t.join();
    };
    for (size_t at = 0; at < blobs.size() && good;) {
        size_t n = 0, bytes = 0;
        for (; n < most && at + n < blobs.size(); n++) {
            const size_t b = pbfBlobSize(blobs[at + n]);
            if (n && bytes + b > kPbfBlockMax) break;
            bytes += b;
        }
        std::vector<PbfPiece> pieces(n);
        spread(n, [&](size_t i) { pbfPiece(blobs[at + i], pieces[i]); });
        for (size_t i = 0; i < n && good;) {
            PbfPiece &q = pieces[i];
            if (q.threw) throw std::bad_alloc();   // (no memory for it, as when read in turn: nitroosm_load's to catch)
            good = q.ok;
            if (!good) break;
            if (q.nodes) {
                if (early) doc.stale = true;   // (a node after ways whose points were looked up)
                doc.nodes.take(std::move(q.nodes->nodes));
                for (auto &t : q.nodes->nodeTags) doc.nodeTags[t.first] = std::move(t.second);
                good = q.read;   // (of a damaged one, the nodes before the damage)
                if (good) unpacked += (size_t)(q.block.end - q.block.p);
                i++;
            } else if (q.onlyWays && !doc.stale) {
                // the blocks of ways from here on, as far as they go in the window: read on the threads, the nodes
                // before them all taken by now
                size_t to = i;
                while (to < n && pieces[to].ok && !pieces[to].threw && pieces[to].onlyWays) to++;
                spread(to - i, [&](size_t j) { pbfWays(pieces[i + j], doc); });
                early = true;
                for (; i < to && good; i++) {
                    PbfPiece &p = pieces[i];
                    if (p.threw) throw std::bad_alloc();
                    if (!p.ways) {   // (its ways carry nodes: read here, in its turn - and what was looked up may lack them)
                        const size_t before = doc.nodes.size();
                        good = pbfData(p.block, k, doc);
                        if (doc.nodes.size() != before) doc.stale = true;
                    } else {
                        for (Way &w : p.ways->ways) {
                            if (doc.wayIndex.count(w.id)) continue;   // (the first of two with one id)
                            doc.wayIndex[w.id] = doc.ways.size();
                            doc.ways.push_back(std::move(w));
                        }
                        for (Relation &r : p.ways->rels) doc.rels.push_back(std::move(r));
                        good = p.waysRead;   // (of a damaged one, the ways before the damage)
                    }
                    if (good) unpacked += (size_t)(p.block.end - p.block.p);
                }
            } else {   // (nodes and ways in one block, or after a node that came late: read here, in its turn)
                const size_t before = doc.nodes.size();
                good = pbfData(q.block, k, doc);
                if (early && (!q.onlyWays || doc.nodes.size() != before)) doc.stale = true;
                if (good) unpacked += (size_t)(q.block.end - q.block.p);
                i++;
            }
        }
        at += n;
    }
    doc.xmlBytes = 10 * unpacked;   // (the glyph budget's size: its XML would be about ten times its blocks unpacked)
    return header;
}

// The elements of an <osm> document, or of one gzip'd, or of a PBF file. false: not one (its root is not <osm>). Read in libxml2's
// recovery: of a file that does not parse whole, a cut-off one say, what it has up to the damage (the element cut off
// included).
// memoryMax: the largest file libxml2 reads straight from memory (its limit; the tests lower it to try the other way).
bool readOsm(const char *data, size_t len, Doc &doc, size_t memoryMax = INT_MAX) {
    if (!len) return false;
    if (isPbf(data, len)) return readPbf(data, len, doc);
    xmlSAXHandler sax;
    memset(&sax, 0, sizeof sax);
    sax.initialized = XML_SAX2_MAGIC;
    sax.startElementNs = onStart;
    sax.endElementNs = onEnd;
    Reader r(doc);
    // (NOENT: an attribute's &amp; as "&", not libxml2's "&#38;", left for a tree builder to undo; NO_XXE: no external
    // entity loaded)
    const int opts = XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING | XML_PARSE_HUGE | XML_PARSE_RECOVER | XML_PARSE_NOENT |
                     XML_PARSE_NO_XXE;
    Feed f{data, len};
    const bool gz = len >= 3 && (uint8_t)data[0] == 0x1f && (uint8_t)data[1] == 0x8b && data[2] == 8;
    GzFeed g(data, gz ? len : 0);
    // (libxml2 reading the file as it goes: up to 2 GB straight from memory, above that through feed, gzip'd through
    // gzFeed)
    const bool direct = !gz && len <= std::min(memoryMax, (size_t)INT_MAX);
    // (about as many nodes as it holds, as for a PBF: an export has a node for every 260 bytes or so, ways and all, a
    // gzip'd one for every 26)
    doc.nodes.expect(len / (gz ? 25 : 250));
    r.ctxt = direct ? xmlNewSAXParserCtxt(&sax, &r)
                    : xmlCreateIOParserCtxt(&sax, &r, gz ? gzFeed : feed, nullptr, gz ? (void *)&g : (void *)&f, XML_CHAR_ENCODING_NONE);
    if (!r.ctxt) return false;
    if (direct) xmlCtxtReadMemory(r.ctxt, data, (int)len, nullptr, nullptr, opts);
    else {
        xmlCtxtUseOptions(r.ctxt, opts);
        xmlParseDocument(r.ctxt);
    }
    xmlFreeParserCtxt(r.ctxt);
    doc.xmlBytes = gz ? g.out : len;
    if (!r.osm) return false;
    if (r.depth >= 3) r.endChild();   // (cut off inside them)
    if (r.depth >= 2) r.endTop();
    return true;
}

// ---- the page ----

constexpr double kR = 6378137;            // (Web Mercator's sphere)
constexpr double kMaxLat = 85.0511287798;   // (where Web Mercator ends: a square world)
double mercX(double lon) { return kR * lon * M_PI / 180; }
double mercY(double lat) {
    lat = std::max(-kMaxLat, std::min(kMaxLat, lat));
    return kR * std::log(std::tan(M_PI / 4 + lat * M_PI / 360));
}

// The page: metres on the ground, x east and y south of its top left (north west) corner.
// A page of few degrees has a straight scale (flat): a degree of latitude is as many metres all over it, a degree of
// longitude as many as at its middle latitude - north-south distances are true, east-west ones at its middle; towards
// its top and bottom what is drawn is a little wider or narrower than on the ground, by kFlatMax at most.
// A page of more degrees is Web Mercator, as OpenStreetMap's own map (shapes true everywhere, sizes growing towards
// the pole): the Mercator metres of its corner, and k, the cosine of the latitude of its Mercator middle - Mercator
// metres times k are metres on the ground there. A place's y on it comes from cubic pieces over the page's
// latitudes (piecesOf) in place of a tangent and a logarithm a place.
constexpr double kFlatMax = 0.06;
constexpr int kPieces = 256;
struct Frame {
    double mx0 = 0, my0 = 0, k = 1;
    double cut = 1e9;   // (a map across the antimeridian: the longitudes east of this are a turn less - antimeridianCut)
    bool flat = false;
    double lat1 = 0, lon0 = 0;   // (flat: the corner, degrees)
    double ys = 0, xs = 0;       // (flat: metres a degree of latitude, a degree of longitude)
    int pieces = 0;               // (Mercator: kPieces, or 0 - no pieces, every y the exact one)
    double plat0 = 0, pinv = 0;   // (a latitude of 1e-7 degrees is (lat - plat0) * pinv pieces in)
    double pc[kPieces][4];        // (a piece's y: a cubic of how far in it the latitude is, 0..1)
};
Pt project(double lat, double lon, const Frame &f) {
    if (lon > f.cut) lon -= 360;
    if (f.flat) return {(lon - f.lon0) * f.xs, (f.lat1 - lat) * f.ys};
    return {(mercX(lon) - f.mx0) * f.k, (f.my0 - mercY(lat)) * f.k};
}
// (a place's whole numbers: on a flat page a subtraction and a multiplication each, on a Mercator page its y from
// the latitude's piece - the exact one where the pieces do not reach, or there are none)
Pt project(const LatLon &p, const Frame &f) {
    const double lon = p.lon > f.cut * 1e7 ? p.lon - 3.6e9 : p.lon;
    if (f.flat) return {(lon - f.lon0 * 1e7) * (f.xs * 1e-7), (f.lat1 * 1e7 - p.lat) * (f.ys * 1e-7)};
    const double t = (p.lat - f.plat0) * f.pinv;
    if (!(t >= 0 && t < f.pieces)) return project(p.latDeg(), p.lonDeg(), f);
    const int i = (int)t;
    const double u = t - i, *c = f.pc[i];
    return {(lon * (kR * M_PI / 180 * 1e-7) - f.mx0) * f.k, ((c[3] * u + c[2]) * u + c[1]) * u + c[0]};
}
// A Mercator page's cubic pieces, over its latitudes and a little beyond: each goes through the exact y and its
// slope at its two ends, so they meet without a step or a bend. They are kept only if they stay within kPieceTol
// page heights of the exact y between their ends too (a page up to the pole may not).
constexpr double kPieceTol = 4e-8;   // (1/200 pixel of a 4096 pixel page 32 times enlarged)
void piecesOf(Frame &f, double minlat, double maxlat, double h) {
    const double pad = (maxlat - minlat) * 0.05, lo = std::max(-kMaxLat, minlat - pad), hi = std::min(kMaxLat, maxlat + pad);
    if (!(hi > lo)) return;
    const double step = (hi - lo) / kPieces;
    auto y = [&](double lat) { return (f.my0 - mercY(lat)) * f.k; };
    auto slope = [&](double lat) { return -f.k * kR * (M_PI / 180) / std::cos(lat * M_PI / 180) * step; };   // (y a piece)
    double worst = 0;
    for (int i = 0; i < kPieces; i++) {
        const double a = lo + step * i, ya = y(a), yb = y(a + step), da = slope(a), db = slope(a + step);
        double *c = f.pc[i];
        c[0] = ya, c[1] = da, c[2] = 3 * (yb - ya) - 2 * da - db, c[3] = 2 * (ya - yb) + da + db;
        for (double u : {0.25, 0.5, 0.75}) worst = std::max(worst, fabs(((c[3] * u + c[2]) * u + c[1]) * u + c[0] - y(a + step * u)));
    }
    if (!(worst <= h * kPieceTol)) return;
    f.pieces = kPieces, f.plat0 = lo * 1e7, f.pinv = 1 / (step * 1e7);
}
Frame frameOf(double minlat, double minlon, double maxlat, double maxlon, double *w, double *h) {
    Frame f;
    // (how much wider than true the edge farther from the equator would be drawn on a flat page)
    const double mid = (minlat + maxlat) / 2, far = std::max(fabs(minlat), fabs(maxlat));
    const double c = std::cos(mid * M_PI / 180);
    if (far < kMaxLat && c / std::cos(far * M_PI / 180) - 1 <= kFlatMax) {
        f.flat = true, f.k = c;
        f.lat1 = maxlat, f.lon0 = minlon;
        f.ys = kR * M_PI / 180, f.xs = f.ys * c;
        *w = (maxlon - minlon) * f.xs;
        *h = (maxlat - minlat) * f.ys;
        return f;
    }
    double y0 = mercY(minlat), y1 = mercY(maxlat), yc = (y0 + y1) / 2;
    f.k = std::cos(2 * std::atan(std::exp(yc / kR)) - M_PI / 2);
    f.mx0 = mercX(minlon), f.my0 = y1;
    *w = (mercX(maxlon) - f.mx0) * f.k;
    *h = (y1 - y0) * f.k;
    piecesOf(f, minlat, maxlat, *h);
    return f;
}


// ---- the style: OpenStreetMap Carto's (CC0; its colours, its widths at zoom 17, its order) ----

constexpr uint32_t kLandColor = 0xfff2efe9;    // (OSM Carto's land colour: the paper, an island in the sea)
constexpr uint32_t kWaterColor = 0xffaad3df;   // (the sea, the rivers, the lakes)
enum Layer { kSea, kLandcover, kWater, kBuilding, kRoad, kBoundary };
struct Style {
    Layer layer;
    uint32_t fill;     // an area's fill, a line's colour (0xAARRGGBB; 0: none)
    uint32_t edge;     // an area's outline, a road's casing, a path's background, a boundary's white line under it
    float width;       // zoom 17 pixels: a road's whole width (its two casings in it), a line's
    float edgeWidth;   // an area's outline, a road's casing (each side), a path's background (each side)
    float edgeAlpha;   // (a path's background: 0.4)
    float alpha;       // (a boundary: 0.5)
    int rank;          // a road's importance (its names placed first, its fill drawn over lesser ones)
    bool area;
    std::vector<float> dash;   // zoom 17 pixels
    bool track = false;        // rails: over the roads' fills of their layer, with no casing and no name
    bool fade = false;         // its lines lighter while thinner than a pixel (not a dark web over a whole city)
};

Style areaStyle(Layer l, uint32_t fill, uint32_t outline = 0, float outlineWidth = 0) { return {l, fill, outline, 0, outlineWidth, 1, 1, 0, true, {}}; }
Style roadStyle(uint32_t fill, uint32_t casing, float width, float casingWidth, int rank) {
    return {kRoad, fill, casing, width, casingWidth, 1, 1, rank, false, {}};
}
Style pathStyle(uint32_t color, float width, std::vector<float> dash, int rank) {   // (a white background under it, 1 px each side)
    return {kRoad, color, 0xffffffff, width, 1, 0.4f, 1, rank, false, std::move(dash)};
}
Style lineStyle(Layer l, uint32_t color, float width) { return {l, color, 0, width, 0, 1, 1, 0, false, {}}; }
// rails: a line of a colour and width; with `under`, that colour's line under it, wider by `side` on each side, and
// the line itself in dashes over it
constexpr int kTrackRank = 10;   // (over the motorway's fill)
Style trackStyle(uint32_t color, float width, bool fade, uint32_t under = 0, float side = 0, std::vector<float> dash = {}) {
    return {kRoad, color, under, width, side, 1, 1, kTrackRank, false, std::move(dash), true, fade};
}

const Style *landcover(const Tags &t) {
    struct Entry {
        const char *key, *value;
        uint32_t fill;
    };
    static const Entry table[] = {
        {"landuse", "residential", 0xffe0dfdf},  {"landuse", "commercial", 0xfff2dad9},    {"landuse", "retail", 0xffffd6d1},
        {"landuse", "industrial", 0xffebdbe8},   {"landuse", "railway", 0xffebdbe8},       {"landuse", "construction", 0xffc7c7b4},
        {"landuse", "brownfield", 0xffc7c7b4},   {"landuse", "grass", 0xffcdebb0},         {"landuse", "meadow", 0xffcdebb0},
        {"landuse", "village_green", 0xffcdebb0}, {"landuse", "flowerbed", 0xffcdebb0},    {"leisure", "garden", 0xffcdebb0},
        {"natural", "grassland", 0xffcdebb0},    {"landuse", "forest", 0xffadd19e},        {"natural", "wood", 0xffadd19e},
        {"natural", "scrub", 0xffc8d7ab},        {"natural", "heath", 0xffd6d99f},         {"leisure", "park", 0xffc8facc},
        {"leisure", "playground", 0xffdffce2},   {"leisure", "dog_park", 0xffdffce2},      {"leisure", "sports_centre", 0xffdffce2},
        {"leisure", "stadium", 0xffdffce2},      {"leisure", "pitch", 0xff88e0be},         {"leisure", "track", 0xff88e0be},
        {"amenity", "parking", 0xffeeeeee},      {"amenity", "school", 0xffffffe5},        {"amenity", "university", 0xffffffe5},
        {"amenity", "college", 0xffffffe5},      {"amenity", "kindergarten", 0xffffffe5},  {"amenity", "hospital", 0xffffffe5},
        {"landuse", "cemetery", 0xffaacbaf},     {"amenity", "grave_yard", 0xffaacbaf},    {"landuse", "allotments", 0xffc9e1bf},
        {"landuse", "farmland", 0xffeef0d5},     {"landuse", "garages", 0xffdfddce},       {"landuse", "religious", 0xffd0d0d0},
        {"amenity", "place_of_worship", 0xffd0d0d0}, {"natural", "sand", 0xfff5e9c6},      {"natural", "bare_rock", 0xffeee5dc},
    };
    static const std::vector<Style> styles = [] {
        std::vector<Style> v;
        for (const Entry &e : table) v.push_back(areaStyle(kLandcover, e.fill));
        return v;
    }();
    for (size_t i = 0; i < sizeof table / sizeof *table; i++)
        if (t.is(table[i].key, table[i].value)) return &styles[i];
    return nullptr;
}

const Style *road(const char *hw, const Tags &t) {
    static const Style motorway = roadStyle(0xffe892a2, 0xffdc2a67, 18, 1, 9), trunk = roadStyle(0xfff9b29c, 0xffc84e2f, 18, 1, 8),
                       primary = roadStyle(0xfffcd6a4, 0xffa06b00, 18, 1, 7), secondary = roadStyle(0xfff7fabf, 0xff707d05, 18, 1, 6),
                       tertiary = roadStyle(0xffffffff, 0xff8f8f8f, 18, 0.8f, 5), motorwayLink = roadStyle(0xffe892a2, 0xffdc2a67, 12, 0.8f, 9),
                       trunkLink = roadStyle(0xfff9b29c, 0xffc84e2f, 12, 0.8f, 8), primaryLink = roadStyle(0xfffcd6a4, 0xffa06b00, 12, 0.8f, 7),
                       secondaryLink = roadStyle(0xfff7fabf, 0xff707d05, 12, 0.8f, 6), tertiaryLink = roadStyle(0xffffffff, 0xff8f8f8f, 12, 0.8f, 5),
                       minor = roadStyle(0xffffffff, 0xffbbbbbb, 12, 0.8f, 4), living = roadStyle(0xffededed, 0xffbbbbbb, 12, 0.8f, 4),
                       pedestrian = roadStyle(0xffdddde8, 0xff999999, 12, 0.8f, 3), unknown = roadStyle(0xffdddddd, 0xffbbbbbb, 7, 0.8f, 2),
                       service = roadStyle(0xffffffff, 0xffbbbbbb, 7, 0.8f, 2), serviceMinor = roadStyle(0xffffffff, 0xffbbbbbb, 3.5f, 0.8f, 2),
                       footway = pathStyle(0xfffa8072, 1.3f, {3, 3}, 1), footwayRough = pathStyle(0xfffa8072, 1.3f, {1, 3, 2, 4}, 1),
                       steps = pathStyle(0xfffa8072, 3, {2, 1}, 1), cycleway = pathStyle(0xff0000ff, 0.9f, {3, 3}, 1),
                       bridleway = pathStyle(0xff008000, 1.2f, {4, 2}, 1), track = pathStyle(0xff996600, 1.5f, {5, 4, 2, 4}, 1);
    struct Entry {
        const char *value;
        const Style *style;
    };
    static const Entry table[] = {
        {"motorway", &motorway},   {"trunk", &trunk},           {"primary", &primary},         {"secondary", &secondary},
        {"tertiary", &tertiary},   {"motorway_link", &motorwayLink}, {"trunk_link", &trunkLink}, {"primary_link", &primaryLink},
        {"secondary_link", &secondaryLink}, {"tertiary_link", &tertiaryLink}, {"unclassified", &minor}, {"residential", &minor},
        {"living_street", &living}, {"pedestrian", &pedestrian}, {"road", &unknown},          {"service", &service},
        {"footway", &footway},     {"path", &footway},          {"steps", &steps},             {"cycleway", &cycleway},
        {"bridleway", &bridleway}, {"track", &track},
    };
    for (const Entry &e : table) {
        if (strcmp(hw, e.value)) continue;
        if (e.style == &service) {   // (parking aisles, driveways, drive-throughs: OSM Carto's narrower service roads)
            const char *k = t.get("service");
            if (k && (!strcmp(k, "parking_aisle") || !strcmp(k, "driveway") || !strcmp(k, "drive-through"))) return &serviceMinor;
        }
        if (e.style == &footway) {   // (a paved one: even dashes)
            const char *k = t.get("surface");
            bool paved = k && (!strcmp(k, "paved") || !strcmp(k, "asphalt") || !strcmp(k, "concrete") || !strcmp(k, "paving_stones") || !strcmp(k, "sett"));
            if (!paved) return &footwayRough;
        }
        return e.style;
    }
    return nullptr;
}

// Rails on the ground, each kind known by its line: a railway's dark line with white dashes (OSM Carto's; lighter in
// a yard, a little thinner for a suburban or a narrow gauge one), a tram's yellow line with a black dot now and then
// (plain yellow is lost on a yellow main road, a dark line makes a city's trams a black web), a metro's grey line
// where it runs on the surface. NULL: no track there now (abandoned, razed, disused, planned, being built), or not a
// track (a platform, a signal box).
const Style *track(const Tags &t) {
    static const Style rail = trackStyle(0xffffffff, 1, false, 0xff707070, 1, {8, 8}),
                       siding = trackStyle(0xffffffff, 0.8f, false, 0xffaaaaaa, 0.6f, {8, 8}),
                       light = trackStyle(0xffffffff, 0.8f, false, 0xff707070, 0.8f, {8, 8}),
                       tram = trackStyle(0xff202020, 2, true, 0xfff7c600, 0, {0.5f, 11.5f}),   // (round ends: a dot)
                       tramYard = trackStyle(0xfff7c600, 1, true), subway = trackStyle(0xff999999, 2, true),
                       miniature = trackStyle(0xff999999, 1.2f, true);
    const char *r = t.get("railway");
    if (!r) return nullptr;
    const char *sv = t.get("service");
    if (!strcmp(r, "rail") || !strcmp(r, "preserved")) return sv && (!strcmp(sv, "yard") || !strcmp(sv, "siding") || !strcmp(sv, "spur")) ? &siding : &rail;
    if (!strcmp(r, "tram")) return sv ? &tramYard : &tram;   // (a depot's tracks: plain, they are too many for dots)
    if (!strcmp(r, "light_rail") || !strcmp(r, "narrow_gauge") || !strcmp(r, "funicular") || !strcmp(r, "monorail")) return &light;
    if (!strcmp(r, "subway")) return &subway;
    if (!strcmp(r, "miniature")) return &miniature;
    return nullptr;
}

int layerOf(const Tags &t) {
    const char *l = t.get("layer");
    return l ? std::max(-9, std::min(9, atoi(l))) : 0;
}
bool yes(const char *v) { return v && strcmp(v, "no") != 0; }

// an administrative boundary of a level (2..10; else NULL): purple dashes at 0.5 over a white line at 0.5 (OSM Carto
// draws the two at 0.5 together: close to that, without compositing a layer)
const Style *adminStyle(int level) {
    static const Style admin[] = {   // (levels 2..6, 7, 8, 9, 10: their width and dashes at zoom 17)
        {kBoundary, 0xff8d618b, 0xffffffff, 2.1f, 0, 0.5f, 0.5f, 0, false, {16, 2, 3, 2}},
        {kBoundary, 0xff8d618b, 0xffffffff, 1.8f, 0, 0.5f, 0.5f, 0, false, {12, 2, 3, 2, 3, 2}},
        {kBoundary, 0xff8d618b, 0xffffffff, 1.6f, 0, 0.5f, 0.5f, 0, false, {10, 2, 2, 2, 3, 2, 2, 2}},
        {kBoundary, 0xff8d618b, 0xffffffff, 1.4f, 0, 0.5f, 0.5f, 0, false, {0, 4, 2, 2, 3, 2, 2, 4}},
        {kBoundary, 0xff8d618b, 0xffffffff, 1.2f, 0, 0.5f, 0.5f, 0, false, {0, 3, 2, 2, 2, 3}},
    };
    return level >= 2 && level <= 10 ? &admin[level <= 6 ? 0 : level - 6] : nullptr;
}
int adminLevel(const Tags &t) {
    const char *a = t.get("admin_level");
    return t.is("boundary", "administrative") && a ? atoi(a) : 0;
}

// What a way or relation with these tags is drawn as (closed: a way whose ends meet, or a multipolygon); NULL: not
// drawn in this version (what is under ground - a metro in its tunnel -, platforms, points of interest, the unknown;
// the routes of buses, trams and trains are relations that are not read at all). A road comes before a track: one
// along a railway that is no more (railway=razed) is a road, a platform tagged as a footway is a footway.
const Style *classify(const Tags &t, bool closed, Layer *layer) {
    static const Style building = areaStyle(kBuilding, 0xffd9d0c9, 0xffb9a99c, 0.5f),   // (outline: the fill darkened 15 %)
        pedestrianArea = areaStyle(kRoad, 0xffdddde8, 0xff999999, 0.8f), waterArea = areaStyle(kWater, kWaterColor),
        river = lineStyle(kWater, kWaterColor, 10), canal = lineStyle(kWater, kWaterColor, 14), stream = lineStyle(kWater, kWaterColor, 3.5f),
        ditch = lineStyle(kWater, kWaterColor, 3);
    const Style *s = nullptr;
    const char *hw = t.get("highway");
    // (a layer below 0 with no tunnel tag is taken as under ground - an underpass, a garage, a car park - but not for
    // water: a stream, a ditch or a pond at layer -1 is on the ground, its layer only says what crosses over it)
    const bool below = layerOf(t) < 0;
    if (yes(t.get("tunnel"))) s = nullptr;
    else if (closed && yes(t.get("building"))) s = below ? nullptr : &building;   // (a station's building too)
    else if (hw) {
        if (below || !strcmp(hw, "corridor") || (yes(t.get("covered")) && strcmp(hw, "pedestrian"))) s = nullptr;
        else if (closed && t.is("area", "yes")) s = &pedestrianArea;
        else s = road(hw, t);
    } else if (const Style *r = track(t)) s = below ? nullptr : r;
    else if (const char *w = t.get("waterway")) {
        if (!strcmp(w, "riverbank")) s = closed ? &waterArea : nullptr;
        else if (!strcmp(w, "river")) s = &river;
        else if (!strcmp(w, "canal")) s = &canal;
        else if (!strcmp(w, "stream")) s = &stream;
        else if (!strcmp(w, "ditch") || !strcmp(w, "drain")) s = &ditch;
    } else if (closed && (t.is("natural", "water") || t.get("water") || t.is("landuse", "reservoir") || t.is("landuse", "basin"))) s = &waterArea;
    else if (below) s = nullptr;
    else if (closed && (s = landcover(t))) {
    } else s = adminStyle(adminLevel(t));
    if (s && layer) *layer = s->layer;
    return s;
}

// ---- the display list ----

struct PathFree {
    void operator()(plutovg_path_t *p) const { plutovg_path_destroy(p); }
};
using Path = std::shared_ptr<plutovg_path_t>;
Path newPath() { return Path(plutovg_path_create(), PathFree()); }

// One thing drawn: a path filled, or stroked (a road's casing and its fill are two of these over one path).
struct Item {
    Path path;
    uint32_t fill = 0, stroke = 0;
    float width = 0, alpha = 1;   // (metres)
    std::vector<float> dash;      // (metres)
    // the drawing order: the Layer, a road's layer tag, its pass (0 casings, 1 fills), its rank; a land cover's size
    int group = 0, layer = 0, rank = 0;
    uint8_t pass = 0;
    bool fade = false;   // (Style::fade; with pass in an int's room: there are millions of items)
    double size = 0;
};

// An item's place in the drawing order: its number among the items, with its box. The items stay where they were built;
// a render goes through these alone, 20 bytes each and in memory order, and takes up an item only when its box is in
// view. (Sorting the items themselves took room for every one of them again, the most memory a load took on a map of
// many items; and a render zoomed in, which is this pass and little else, read a box out of every 96 bytes.)
struct Drawn {
    nd::Box box;
    uint32_t item;
};

// A feature as read: what it is drawn as, its rings (an area's, closed) or its line, in latitude and longitude; an
// area's open chains (a multipolygon whose ways off the page were left out of the export), closed along the page.
struct Feature {
    const Style *style;
    int layer;
    bool bridge;
    std::vector<std::vector<LatLon>> lines;
    std::vector<std::vector<LatLon>> open;
    std::string name;   // (an area whose name is written in it: a square's, a park's, a water's)
    int nameKind = 0;   // (AreaName's kinds)
    bool sea = false;   // (the sea: `open` are the coast's chains, the sea on the right of each: closeCoast)
    bool seaAround = false;   // (if those give no ring, the whole page is sea: the file's coast is islands)
};

// What a name is written in: 0 Latin letters alone (with their extensions, the digits, punctuation and symbols),
// 1 Greek or Cyrillic among them, 2 another script's. This reader sets a letter after a letter from the left, each as
// the font has it: right for the first two, and for nothing else - Arabic came out as its letters unjoined, in
// reverse, read by nobody.
int scriptOf(std::string_view n) {
    int script = 0;
    for (size_t i = 0; i < n.size() && script < 2;) {
        uint32_t c = (unsigned char)n[i++];
        int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (more) c &= 0x3f >> more;
        for (; more && i < n.size() && (n[i] & 0xc0) == 0x80; more--) c = c << 6 | (n[i++] & 0x3f);
        const bool latin = c < 0x370 || (c >= 0x1e00 && c < 0x1f00) || (c >= 0x2000 && c < 0x2c00) || (c >= 0x2c60 && c < 0x2c80) || (c >= 0xa720 && c < 0xa800);
        const bool greekCyrillic = (c >= 0x370 && c < 0x530) || (c >= 0x1f00 && c < 0x2000) || (c >= 0xa640 && c < 0xa6a0);
        script = std::max(script, latin ? 0 : greekCyrillic ? 1 : 2);
    }
    return script;
}
// The name written on the map, empty if none. The user's order: the int_name (the international one) if there is one;
// the name if it is in Latin letters; the English name; the name if it is Greek or Cyrillic; else none - a name this
// reader cannot write (scriptOf) is left out, what it names is drawn all the same.
// An int_name may list its variants ("Salib, Salb", "Al Jari;Al Jiri;Jivi" in the Gulf states' data): the first of them.
std::string_view labelName(const Tags &t) {
    auto tag = [&](const char *key) {
        const char *v = t.get(key);
        return v ? std::string_view(v) : std::string_view();
    };
    std::string_view n = tag("int_name");
    n = n.substr(0, n.find_first_of(";,"));
    while (!n.empty() && n.front() == ' ') n.remove_prefix(1);
    while (!n.empty() && n.back() == ' ') n.remove_suffix(1);
    if (!n.empty() && scriptOf(n) < 2) return n;
    const std::string_view name = tag("name");
    const int script = name.empty() ? 2 : scriptOf(name);
    if (script == 0) return name;
    n = tag("name:en");
    if (!n.empty() && scriptOf(n) < 2) return n;
    return script == 1 ? name : std::string_view();
}

// The kinds of area whose name is written in it (OSM Carto's: their text colours): 0 none.
enum { kNameNone, kNameSquare, kNamePark, kNameWater };
int areaNameKind(const Tags &t) {
    if (labelName(t).empty()) return kNameNone;
    if (t.is("natural", "water") || t.get("water") || t.is("waterway", "riverbank") || t.is("landuse", "reservoir") || t.is("landuse", "basin")) return kNameWater;
    if (t.is("leisure", "park") || t.is("leisure", "garden") || t.is("landuse", "forest") || t.is("natural", "wood")) return kNamePark;
    if (t.is("highway", "pedestrian")) return kNameSquare;
    return kNameNone;
}
// a named area's rings on the page (in page metres), for its name to be placed in
struct AreaName {
    std::string name;
    int kind;
    std::vector<std::vector<Pt>> rings;
    double size;   // (its box's area: the larger first)
};

// Ways' node lists joined end to end (either way round) where their ends meet: the rings that close, and the chains
// that do not.
void joinChains(std::vector<std::vector<int64_t>> pieces, std::vector<std::vector<int64_t>> &closed, std::vector<std::vector<int64_t>> &open) {
    pieces.erase(std::remove_if(pieces.begin(), pieces.end(), [](const std::vector<int64_t> &p) { return p.size() < 2; }), pieces.end());
    while (!pieces.empty()) {
        std::vector<int64_t> c = std::move(pieces.back());
        pieces.pop_back();
        for (bool grown = true; grown && c.front() != c.back();) {
            grown = false;
            for (size_t i = 0; i < pieces.size(); i++) {
                std::vector<int64_t> &q = pieces[i];
                if (q.front() == c.back()) c.insert(c.end(), q.begin() + 1, q.end());
                else if (q.back() == c.back()) c.insert(c.end(), q.rbegin() + 1, q.rend());
                else if (q.back() == c.front()) c.insert(c.begin(), q.begin(), q.end() - 1);
                else if (q.front() == c.front()) c.insert(c.begin(), q.rbegin(), q.rend() - 1);
                else continue;
                pieces.erase(pieces.begin() + (long)i);
                grown = true;
                break;
            }
        }
        (c.size() >= 4 && c.front() == c.back() ? closed : open).push_back(std::move(c));
    }
}

// The open chains of one area closed along the page (0..w, 0..h), together: each clipped from where it first enters the
// page to where it last leaves it; from a chain's exit the page's edge is followed, one way round, to the next chain
// end met there, and that chain followed (backwards when it is met at its exit), until the ring is back at its first
// chain's entry. Both ways round are tried, and the one whose rings are smaller in all is kept: the area's side, as an
// export cuts a large area (a river across the page: the water between its banks). Chains that do not cross the page,
// or start or end on it (no edge to close along), are left out. false: none is left.
bool closeChains(const std::vector<std::vector<Pt>> &chains, double w, double h, std::vector<std::vector<Pt>> &rings) {
    auto inside = [&](Pt p) { return p.x >= 0 && p.x <= w && p.y >= 0 && p.y <= h; };
    // (Liang-Barsky: the part of a -> b on the page, t0..t1; false: none)
    auto clip = [&](Pt a, Pt b, double &t0, double &t1) {
        t0 = 0, t1 = 1;
        double dx = b.x - a.x, dy = b.y - a.y, pq[4][2] = {{-dx, a.x}, {dx, w - a.x}, {-dy, a.y}, {dy, h - a.y}};
        for (auto &k : pq) {
            if (k[0] == 0) {
                if (k[1] < 0) return false;
            } else {
                double t = k[1] / k[0];
                if (k[0] < 0) t0 = std::max(t0, t);
                else t1 = std::min(t1, t);
            }
        }
        return t0 < t1;
    };
    std::vector<std::vector<Pt>> qs;
    for (const std::vector<Pt> &chain : chains) {
        size_t n = chain.size();
        if (n < 2 || inside(chain.front()) || inside(chain.back())) continue;
        size_t i = 0, j = n - 1;
        double t0 = 0, t1 = 0, u0 = 0, u1 = 0;
        while (i + 1 < n && !clip(chain[i], chain[i + 1], t0, t1)) i++;
        if (i + 1 >= n) continue;
        while (j > i && !clip(chain[j - 1], chain[j], u0, u1)) j--;
        std::vector<Pt> q{{chain[i].x + t0 * (chain[i + 1].x - chain[i].x), chain[i].y + t0 * (chain[i + 1].y - chain[i].y)}};
        for (size_t k = i + 1; k <= j - 1; k++) q.push_back(chain[k]);
        q.push_back({chain[j - 1].x + u1 * (chain[j].x - chain[j - 1].x), chain[j - 1].y + u1 * (chain[j].y - chain[j - 1].y)});
        qs.push_back(std::move(q));
    }
    if (qs.empty()) return false;
    // (a point of the edge as the distance along it clockwise from the top left corner; the corners. The edge it is
    // nearest to: a cut point is a rounding off its edge - one 3e-14 m inside the right edge was taken for the left
    // edge's, and a river across the page was not filled in a build with fused multiply-adds, the viewers')
    const double per = 2 * (w + h);
    auto along = [&](Pt p) {
        const double d[4] = {fabs(p.y), fabs(w - p.x), fabs(h - p.y), fabs(p.x)};
        const int k = (int)(std::min_element(d, d + 4) - d);
        const double x = std::max(0.0, std::min(w, p.x)), y = std::max(0.0, std::min(h, p.y));
        return k == 0 ? x : k == 1 ? w + y : k == 2 ? w + h + (w - x) : 2 * w + h + (h - y);
    };
    const Pt corner[4] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
    const double at[4] = {0, w, w + h, 2 * w + h};
    // (the chains' ends in their order round the edge; the arcs of the edge between neighbouring ends join them into
    // rings - every other arc, from the first end or from the second: the two ways an edge can close them, whatever
    // way round each chain runs)
    struct End {
        double at;
        size_t chain;
        bool start;
    };
    std::vector<End> ends;
    for (size_t i = 0; i < qs.size(); i++) ends.push_back({along(qs[i].front()), i, true}), ends.push_back({along(qs[i].back()), i, false});
    std::stable_sort(ends.begin(), ends.end(), [](const End &a, const End &b) { return a.at < b.at; });
    const size_t m = ends.size();
    std::vector<size_t> pos(m);   // (chain i's start at pos[2 i], its end at pos[2 i + 1])
    for (size_t k = 0; k < m; k++) pos[2 * ends[k].chain + (ends[k].start ? 0 : 1)] = k;
    auto cw = [&](double from, double to) { return fmod(to - from + per, per); };
    auto shoelace = [](const std::vector<Pt> &r) {
        double a = 0;
        for (size_t k = 0; k < r.size(); k++) a += r[k].x * r[(k + 1) % r.size()].y - r[(k + 1) % r.size()].x * r[k].y;
        return fabs(a) / 2;
    };
    double bestArea = 0;
    for (size_t choice = 0; choice < 2; choice++) {
        std::vector<char> used(qs.size(), 0);
        std::vector<std::vector<Pt>> rs;
        double total = 0;
        for (size_t first = 0; first < qs.size(); first++) {
            if (used[first]) continue;
            std::vector<Pt> r;
            size_t cur = first;
            bool fwd = true;
            for (size_t guard = 0; guard <= qs.size(); guard++) {
                used[cur] = 1;
                const std::vector<Pt> &q = qs[cur];
                if (fwd) r.insert(r.end(), q.begin(), q.end());
                else r.insert(r.end(), q.rbegin(), q.rend());
                size_t k = pos[2 * cur + (fwd ? 1 : 0)];   // (the end it is at)
                bool ahead = (k + m - choice) % 2 == 0;     // (its arc runs clockwise to the next end, else back to the previous)
                size_t to = ahead ? (k + 1) % m : (k + m - 1) % m;
                double a0 = ends[k].at, span = ahead ? cw(a0, ends[to].at) : cw(ends[to].at, a0);
                std::vector<std::pair<double, int>> cs;   // (the corners on the arc)
                for (int c = 0; c < 4; c++) {
                    double d = ahead ? cw(a0, at[c]) : cw(at[c], a0);
                    if (d > 0 && d < span) cs.push_back({d, c});
                }
                std::sort(cs.begin(), cs.end());
                for (auto &c : cs) r.push_back(corner[c.second]);
                const End &e = ends[to];
                if (e.chain == first || used[e.chain]) break;   // (back at the first chain: closed)
                cur = e.chain;
                fwd = e.start;
            }
            total += shoelace(r);
            rs.push_back(std::move(r));
        }
        if (choice == 0 || total < bestArea) rings = std::move(rs), bestArea = total;
    }
    return !rings.empty();
}
// The sea's rings on a page (0..w, 0..h), from the coast's chains. OSM has no sea, only its coastline: ways with the
// land on their left and the sea on their right. A chain is cut where it leaves the page; an end inside the page -
// the coast goes on in a country the file does not have - is taken straight to the nearest edge, but not to one the
// coast runs away from there, by the way its last stretch ran (New York's coast ends at Connecticut running
// north-east, 66 km from the page's bottom edge and 158 km from its right one: taken south, across Long Island, all
// the sea east of that line was left land). From where a piece
// ends the edge is followed clockwise (the sea stays on the right) to the next piece's start met there, and that
// piece followed, until the ring is back at its first piece. What lies on the sea's side of a cut end is sea then,
// a neighbour's land too: the file does not say where that coast runs.
// An end with another chain's start nearer to it than the edge is to either goes on there, the two are one chain: a
// region's extract leaves the ragged end of its coast in pieces (Russia's far east: three, 54 km of the page between
// them at most and 500 km to its edge). Each taken to the edge, their lines crossed, the rings lay over each other and
// land and sea changed places on the whole page.
void closeCoast(const std::vector<std::vector<Pt>> &chains, double w, double h, std::vector<std::vector<Pt>> &rings) {
    struct Piece {
        std::vector<Pt> pts;
        double from = 0, to = 0;   // (its ends along the edge, clockwise from the top left corner)
    };
    std::vector<Piece> ps;
    auto finite = [](const Pt &p) { return std::isfinite(p.x) && std::isfinite(p.y); };
    // (Liang-Barsky: the part of a -> b on the page, t0..t1; false: none)
    auto clip = [&](const Pt &a, const Pt &b, double &t0, double &t1) {
        t0 = 0, t1 = 1;
        const double dx = b.x - a.x, dy = b.y - a.y, pq[4][2] = {{-dx, a.x}, {dx, w - a.x}, {-dy, a.y}, {dy, h - a.y}};
        for (auto &k : pq) {
            if (k[0] == 0) {
                if (k[1] < 0) return false;
                continue;
            }
            const double t = k[1] / k[0];
            if (k[0] < 0) t0 = std::max(t0, t);
            else t1 = std::min(t1, t);
        }
        return t0 <= t1;
    };
    auto nearest = [&](const Pt &p) {   // (the edge nearest to a point: 0 top, 1 right, 2 bottom, 3 left)
        const double d[4] = {fabs(p.y), fabs(w - p.x), fabs(h - p.y), fabs(p.x)};
        return (int)(std::min_element(d, d + 4) - d);
    };
    // (which way a chain runs on beyond an end of it: from where it is a tenth of the page back, to that end; a
    // piece that never gets that far - a stub of a way across a border - does not say: 0, 0)
    const double back = 0.1 * std::min(w, h);
    auto beyond = [&](const std::vector<Pt> &c, bool end) {
        const Pt &e = end ? c.back() : c.front();
        for (size_t i = 1; i < c.size(); i++) {
            const Pt &q = end ? c[c.size() - 1 - i] : c[i];
            if (finite(q) && hypot(q.x - e.x, q.y - e.y) >= back) return Pt{e.x - q.x, e.y - q.y};
        }
        return Pt{0, 0};
    };
    // (an end on the page, straight to the nearest edge of those it runs towards; none said: the nearest of all)
    auto toEdge = [&](const Pt &p, const Pt &dir) {
        const double d[4] = {p.y, w - p.x, h - p.y, p.x}, toward[4] = {-dir.y, dir.x, dir.y, -dir.x};
        int k = -1;
        for (int i = 0; i < 4; i++)
            if (toward[i] > 0 && (k < 0 || d[i] < d[k])) k = i;
        if (k < 0) k = nearest(p);
        return k == 0 ? Pt{p.x, 0} : k == 1 ? Pt{w, p.y} : k == 2 ? Pt{p.x, h} : Pt{0, p.y};
    };
    auto along = [&](const Pt &p) {
        const int k = nearest(p);
        const double x = std::max(0.0, std::min(w, p.x)), y = std::max(0.0, std::min(h, p.y));
        return k == 0 ? x : k == 1 ? w + y : k == 2 ? w + h + (w - x) : 2 * w + h + (h - y);
    };
    const size_t none = (size_t)-1;
    std::vector<size_t> next(chains.size(), none);   // (the chain a chain goes on in)
    std::vector<char> goesOn(chains.size(), 0);       // (a chain that is another's next)
    {
        auto onPage = [&](const Pt &p) { return finite(p) && p.x >= 0 && p.x <= w && p.y >= 0 && p.y <= h; };
        auto edgeAway = [&](const Pt &p) { return std::min(std::min(p.x, w - p.x), std::min(p.y, h - p.y)); };
        struct Gap {
            double d;
            size_t from, to;
        };
        std::vector<size_t> loose;   // (the chains with an end on the page)
        std::vector<Gap> gaps;
        for (size_t i = 0; i < chains.size(); i++)
            if (chains[i].size() >= 2 && (onPage(chains[i].front()) || onPage(chains[i].back()))) loose.push_back(i);
        if (loose.size() <= 256)   // (more of them: a broken file's loose pieces, each to the edge)
            for (size_t a : loose)
                for (size_t b : loose) {
                    const Pt &e = chains[a].back(), &t = chains[b].front();
                    if (a == b || !onPage(e) || !onPage(t)) continue;
                    const double d = hypot(t.x - e.x, t.y - e.y);
                    if (d < std::min(edgeAway(e), edgeAway(t))) gaps.push_back({d, a, b});
                }
        std::sort(gaps.begin(), gaps.end(), [](const Gap &a, const Gap &b) { return a.d != b.d ? a.d < b.d : a.from != b.from ? a.from < b.from : a.to < b.to; });
        for (const Gap &g : gaps) {   // (the nearest first)
            if (next[g.from] != none || goesOn[g.to]) continue;
            size_t last = g.to;
            while (next[last] != none) last = next[last];
            if (last == g.from) continue;   // (back into itself: no ring made of them)
            next[g.from] = g.to, goesOn[g.to] = 1;
        }
    }
    std::vector<Pt> joined;
    for (size_t head = 0; head < chains.size(); head++) {
        if (goesOn[head]) continue;
        joined.clear();
        for (size_t k = next[head] == none ? none : head; k != none; k = next[k]) joined.insert(joined.end(), chains[k].begin(), chains[k].end());
        const std::vector<Pt> &c = next[head] == none ? chains[head] : joined;
        Piece cur;
        auto finish = [&](bool onPage) {   // (onPage: the chain ends there)
            if (cur.pts.empty()) return;
            if (onPage) cur.pts.push_back(toEdge(cur.pts.back(), beyond(c, true)));
            if (cur.pts.size() >= 2) ps.push_back(std::move(cur));
            cur = Piece();
        };
        for (size_t i = 0; i + 1 < c.size(); i++) {
            double t0, t1;
            if (!finite(c[i]) || !finite(c[i + 1]) || !clip(c[i], c[i + 1], t0, t1)) {
                finish(false);
                continue;
            }
            const double dx = c[i + 1].x - c[i].x, dy = c[i + 1].y - c[i].y;
            if (cur.pts.empty()) {
                if (i == 0 && t0 <= 0) cur.pts.push_back(toEdge(c[0], beyond(c, false)));   // (the chain starts on the page)
                cur.pts.push_back({c[i].x + t0 * dx, c[i].y + t0 * dy});
            }
            cur.pts.push_back({c[i].x + t1 * dx, c[i].y + t1 * dy});
            if (t1 < 1) finish(false);
        }
        finish(true);
    }
    const double per = 2 * (w + h);
    const Pt corner[4] = {{0, 0}, {w, 0}, {w, h}, {0, h}};
    const double at[4] = {0, w, w + h, 2 * w + h};
    auto cw = [&](double a, double b) { return b >= a ? b - a : b - a + per; };
    std::set<std::pair<double, size_t>> starts;   // (the pieces in no ring yet, by where they start)
    for (size_t i = 0; i < ps.size(); i++) {
        ps[i].from = along(ps[i].pts.front()), ps[i].to = along(ps[i].pts.back());
        starts.insert({ps[i].from, i});
    }
    while (!starts.empty()) {
        const size_t first = starts.begin()->second;
        starts.erase(starts.begin());
        std::vector<Pt> r;
        for (size_t cur = first;;) {
            r.insert(r.end(), ps[cur].pts.begin(), ps[cur].pts.end());
            const double here = ps[cur].to, home = cw(here, ps[first].from);
            auto next = starts.lower_bound({here, 0});
            if (next == starts.end()) next = starts.begin();
            const bool closes = starts.empty() || home <= cw(here, next->first);
            const double span = closes ? home : cw(here, next->first);
            std::pair<double, int> passed[4];   // (the corners on the way)
            int n = 0;
            for (int k = 0; k < 4; k++) {
                const double d = cw(here, at[k]);
                if (d > 0 && d < span) passed[n++] = {d, k};
            }
            std::sort(passed, passed + n);
            for (int k = 0; k < n; k++) r.push_back(corner[passed[k].second]);
            if (closes) break;
            cur = next->second;
            starts.erase(next);
        }
        if (r.size() >= 3) rings.push_back(std::move(r));
    }
}
// one open chain closed along the page (closeChains)
bool closeAlongBounds(const std::vector<Pt> &chain, double w, double h, std::vector<Pt> &out) {
    std::vector<std::vector<Pt>> rings;
    if (!closeChains({chain}, w, h, rings) || rings.size() != 1) return false;
    out = std::move(rings[0]);
    return true;
}

// the points of a way's nodes, in runs of present nodes (a node missing from the file breaks a line there)
std::vector<std::vector<LatLon>> runs(const Doc &d, const std::vector<int64_t> &nds, NodeRuns::Last *last = nullptr) {
    std::vector<std::vector<LatLon>> out(1);
    const size_t count = nds.size();
    out.back().reserve(count);
    for (size_t i = 0; i < count && i < kAhead; i++) d.nodes.prefetch(nds[i]);
    for (size_t i = 0; i < count; i++) {
        if (i + kAhead < count) d.nodes.prefetch(nds[i + kAhead]);
        if (const LatLon *q = last ? d.nodes.find(nds[i], *last) : d.nodes.find(nds[i])) out.back().push_back(*q);
        else if (!out.back().empty()) out.emplace_back();
    }
    if (out.back().empty()) out.pop_back();
    return out;
}
// A block's ways, read on a thread: what each is drawn as and, of those features() draws as they are, the points -
// what features() would find at the end, no node coming after (readPbf sees to that: Doc::stale).
void earlyPoints(const Doc &all, Doc &piece) {
    NodeRuns::Last last;
    for (Way &w : piece.ways) {
        const bool closed = w.nds.size() >= 4 && w.nds.front() == w.nds.back();
        w.style = classify(w.tags, closed, nullptr);
        w.early = true;
        if (w.style && w.style->layer != kBoundary) w.lines = runs(all, w.nds, &last);
    }
}

// ---- the names ----

// The names' size (the font size, in metres): a street's follows the width its class is drawn at (OSM Carto's zoom 17
// width), so a name fits its street - a main road's larger than a side street's, a path's the least; the places' and
// the areas' names so many times a residential street's (placeKind; squares and parks 1.2, waters 1.5). Readable when
// zoomed in, not necessarily at 100 %.
constexpr float kLabelOfWidth = 2.0f / 3;   // (of the street's whole drawn width: the user's, after trying 0.45)
constexpr float kLabelMinM = 4.0f;       // (a path's - its line is a metre wide - readable among a park's paths: the user's)
// The smallest letters drawn, in pixels. At 4 the names were there and could not be read - grey specks along the
// streets, a quarter of that zoom's drawing time for nothing -; one zoom step (the square root of 2) further in they
// can: the user's, on Budapest's map.
constexpr float kLabelMinPx = 5.66f;
// The most a large page's names grow by (labelScale). The growth is the streets': theirs readable at 1600 %. On a
// country's page no zoom shows a street's name on its street, and the places' names, grown with them, covered the map
// (the Gulf states', 2700 km: every name 103 times its size, a suburb's 65 pixels at 1600 % with the next suburb 70
// pixels away). The user's: a largest factor - 25, after 50 was tried on that map's Dubai: a city's name 27 pixels
// at 1600 %, a suburb's 16. A country's whole page shows no name then; they come as it is zoomed into.
constexpr double kLabelMaxScale = 25;
// The smallest letters that get their white halo. Under smaller ones it is hardly more than a pixel on each side,
// and stroking the letters' outlines for it was nine tenths of the names' time (the user's, from pictures side by
// side: it cannot be seen under 16 pixels).
constexpr float kHaloMinPx = 16;
constexpr float kResidentialPx = 12;     // (a residential street's zoom 17 width)
// The names' glyphs at most, the more important first (the rest left out): 100 000, or one for every 1000 bytes of the
// file if that is more. Real exports need one for every 1.7 - 7.6 KB (Budapest's 1 GB 286 000, Berlin's 4.3 GB
// 1 032 000); a small file of long named roads, their names every few hundred metres, would ask for millions (a 1 MB
// one 44 million, 3.9 GB: a glyph with its label is about 88 bytes).
size_t glyphBudget(size_t len) { return std::max<size_t>(100000, len / 1000); }

// a character of a name, placed: its baseline origin and the angle it is turned by (radians, y down)
struct Glyph {
    plutovg_font_face_t *face;
    uint32_t cp;
    float x, y, angle, size;
};
// A name placed at load: its glyphs where they go (their outlines are the font face's, from its glyph cache when drawn:
// a letter's outline once, not once for every time it is in a name).
struct Label {
    std::vector<Glyph> glyphs;   // (every code point, spaces too)
    uint32_t text = 0xff000000, halo = 0xffffffff;
    float size = kLabelMinM;
    nd::Box box{0, 0, 0, 0};
};

double ringArea(const plutovg_path_t *p) {   // (of the path's extents: the order of land cover, larger first)
    plutovg_rect_t r;
    plutovg_path_extents(p, &r, false);
    return (double)r.w * r.h;
}

// Geometry far off the page cut at a frame around it. A damaged file (one changed delta moves every node after it) or a
// typo puts a node thousands of kilometres away: a building or a footway across the world, whose dashes plutovg makes
// along all of it (millions: seconds each). Only what reaches past the frame is cut, far enough out that nothing on
// the page changes.
struct Cut {
    double x0, y0, x1, y1;
    bool in(const Pt &p) const { return p.x >= x0 && p.x <= x1 && p.y >= y0 && p.y <= y1; }
};
Cut cutAround(double w, double h) {   // (the page and twice its size around it)
    double m = 2 * std::max(w, h);
    return {-m, -m, w + m, h + m};
}
// a ring cut to the frame (Sutherland-Hodgman, edge by edge: even-odd filling inside the frame stays as it was)
std::vector<Pt> cutRing(std::vector<Pt> a, const Cut &c) {
    std::vector<Pt> b;
    for (int e = 0; e < 4 && !a.empty(); e++) {
        auto inside = [&](const Pt &p) { return e == 0 ? p.x >= c.x0 : e == 1 ? p.x <= c.x1 : e == 2 ? p.y >= c.y0 : p.y <= c.y1; };
        auto cross = [&](const Pt &p, const Pt &q) {
            double v = e == 0 ? c.x0 : e == 1 ? c.x1 : e == 2 ? c.y0 : c.y1;
            double t = e < 2 ? (v - p.x) / (q.x - p.x) : (v - p.y) / (q.y - p.y);
            return e < 2 ? Pt{v, p.y + t * (q.y - p.y)} : Pt{p.x + t * (q.x - p.x), v};
        };
        b.clear();
        for (size_t i = 0; i < a.size(); i++) {
            const Pt &p = a[i], &q = a[(i + 1) % a.size()];
            if (inside(p)) b.push_back(p);
            if (inside(p) != inside(q)) b.push_back(cross(p, q));
        }
        a.swap(b);
    }
    return a;
}
// a line cut to the frame: the pieces in it (Liang-Barsky, segment by segment)
void cutLine(const std::vector<Pt> &pts, const Cut &c, std::vector<std::vector<Pt>> &out) {
    std::vector<Pt> cur;
    for (size_t i = 0; i + 1 < pts.size(); i++) {
        const Pt &p = pts[i], &q = pts[i + 1];
        double t0 = 0, t1 = 1, dx = q.x - p.x, dy = q.y - p.y;
        bool hit = true;
        for (auto [d, r] : {std::pair<double, double>{-dx, p.x - c.x0}, {dx, c.x1 - p.x}, {-dy, p.y - c.y0}, {dy, c.y1 - p.y}}) {
            if (d == 0) hit = hit && r >= 0;
            else if (d < 0) t0 = std::max(t0, r / d);
            else t1 = std::min(t1, r / d);
        }
        if (!hit || t0 > t1) {
            if (cur.size() >= 2) out.push_back(cur);
            cur.clear();
            continue;
        }
        if (t0 > 0 || cur.empty()) {   // (it comes in here: a new piece)
            if (cur.size() >= 2) out.push_back(cur);
            cur.assign(1, Pt{p.x + t0 * dx, p.y + t0 * dy});
        }
        cur.push_back(Pt{p.x + t1 * dx, p.y + t1 * dy});
        if (t1 < 1) {   // (it goes out here)
            out.push_back(cur);
            cur.clear();
        }
    }
    if (cur.size() >= 2) out.push_back(cur);
}

}   // namespace

struct nitroosm {
    Frame frame;
    double w = 0, h = 0;
    uint32_t paper = kLandColor;
    std::vector<Item> items;       // (as they were built)
    std::vector<Drawn> order;      // (the items in drawing order: Drawn)
    std::vector<Label> labels;     // (placed at load: drawn over the items when large enough to read)
    std::vector<AreaName> areaNames;   // (while loading: the named areas, for placeLabels)
    size_t maxGlyphs = 100000;     // (glyphBudget of the file)
    float labelScale = 1;          // (every name's size times this: a large page's, readable at 800 %)
};

// metres on the ground per zoom 17 pixel: Web Mercator's zoom 17 pixel, times the page's k
static float z17(const nitroosm &o) { return (float)(2 * M_PI * kR / 256 / 131072 * o.frame.k); }

static void addItem(nitroosm &o, Item it) {
    float m = it.stroke >> 24 ? it.width / 2 : 0;
    o.order.push_back({nd::pathBox(it.path.get(), m), (uint32_t)o.items.size()});
    o.items.push_back(std::move(it));
}

// a feature's items: an area filled (all its rings one even-odd path) and outlined; a road's casing and fill, a
// path's background and line, a line
static void addFeature(nitroosm &o, const Feature &f) {
    const Style &s = *f.style;
    Path path = newPath();
    std::vector<std::vector<Pt>> named;   // (a named area's rings)
    const Cut cut = cutAround(o.w, o.h);
    bool wasCut = false;
    float bx0 = 1e30f, by0 = 1e30f, bx1 = -1e30f, by1 = -1e30f;   // (the points' box before any cut: its size orders areas)
    auto addPts = [&](const std::vector<Pt> &pts) {
        if (f.nameKind) named.push_back(pts);
        for (size_t i = 0; i < pts.size(); i++) {
            if (i) plutovg_path_line_to(path.get(), (float)pts[i].x, (float)pts[i].y);
            else plutovg_path_move_to(path.get(), (float)pts[i].x, (float)pts[i].y);
        }
        if (s.area) plutovg_path_close(path.get());
    };
    auto add = [&](const std::vector<Pt> &pts) {
        bool far = false;
        for (const Pt &p : pts) {
            bx0 = std::min(bx0, (float)p.x), by0 = std::min(by0, (float)p.y), bx1 = std::max(bx1, (float)p.x), by1 = std::max(by1, (float)p.y);
            far = far || !cut.in(p);
        }
        if (!far) return addPts(pts);
        wasCut = true;
        if (s.area) {
            std::vector<Pt> r = cutRing(pts, cut);
            if (r.size() >= 3) addPts(r);
            return;
        }
        std::vector<std::vector<Pt>> pieces;
        cutLine(pts, cut, pieces);
        for (const auto &piece : pieces) addPts(piece);
    };
    std::vector<Pt> pts;
    size_t elements = 0;   // (the path's room made at once: two elements a point, two a ring's close)
    for (const auto &line : f.lines) elements += 2 * line.size() + 2;
    plutovg_path_reserve(path.get(), (int)std::min<size_t>(elements, INT_MAX / 2));
    for (const auto &line : f.lines) {
        pts.clear();
        for (const LatLon &q : line) pts.push_back(project(q, o.frame));
        add(pts);
    }
    if (f.sea) {   // (the coast's chains closed along the page, the sea on their right)
        std::vector<std::vector<Pt>> chains, rings;
        for (const auto &line : f.open) {
            chains.emplace_back();
            for (const LatLon &q : line) chains.back().push_back(project(q, o.frame));
        }
        closeCoast(chains, o.w, o.h, rings);
        if (rings.empty() && f.seaAround) rings.push_back({{0, 0}, {o.w, 0}, {o.w, o.h}, {0, o.h}});
        for (const auto &r : rings) add(r);
    } else if (!f.open.empty()) {   // (an area's chains open at both ends, off the page: closed along it, together)
        std::vector<std::vector<Pt>> chains, rings;
        for (const auto &line : f.open) {
            chains.emplace_back();
            for (const LatLon &q : line) chains.back().push_back(project(q, o.frame));
        }
        if (closeChains(chains, o.w, o.h, rings))
            for (const auto &r : rings) add(r);
    }
    if (plutovg_path_get_elements(path.get(), nullptr) == 0) return;
    // (an area's size, its order among the others: of all its points, cut or not)
    const double size = wasCut ? (double)(bx1 - bx0) * (by1 - by0) : ringArea(path.get());
    if (!named.empty()) o.areaNames.push_back({f.name, f.nameKind, std::move(named), size});
    float px = z17(o);
    Item base;
    base.path = path;
    base.group = s.layer;
    base.layer = s.layer == kRoad ? f.layer : 0;
    base.rank = s.rank;
    if (s.area) {
        Item a = base;
        a.fill = s.fill;
        a.stroke = s.edge;
        a.width = s.edgeWidth * px;
        a.size = size;
        addItem(o, std::move(a));
        return;
    }
    std::vector<float> dash;
    for (float d : s.dash) dash.push_back(d * px);
    if (s.layer == kRoad && s.dash.empty() && !s.track) {   // (a road: its casing under, its fill over; a bridge's casing black)
        Item c = base;
        c.stroke = f.bridge ? 0xff000000 : s.edge;
        c.width = s.width * px;
        addItem(o, std::move(c));
        Item l = base;
        l.pass = 1;
        l.stroke = s.fill;
        l.width = (s.width - 2 * s.edgeWidth) * px;
        addItem(o, std::move(l));
        return;
    }
    if (s.edge >> 24) {   // (a path's background, a boundary's white line, a track's line under its dashes)
        Item b = base;
        b.stroke = s.edge;
        b.alpha = s.edgeAlpha;
        b.pass = s.track;   // (a track's: over the roads' fills, where its dashes are)
        b.fade = s.fade;
        b.width = (s.width + 2 * s.edgeWidth) * px;
        addItem(o, std::move(b));
    }
    Item l = base;
    l.pass = 1;
    l.stroke = s.fill;
    l.alpha = s.alpha;
    l.rank = s.rank + s.track;   // (a track's dashes over every track's line under them: at a switch too)
    l.fade = s.fade;
    l.width = s.width * px;
    l.dash = std::move(dash);
    addItem(o, std::move(l));
}

// the points of node ids (those in the file)
static std::vector<LatLon> points(const Doc &d, const std::vector<int64_t> &nds) {
    std::vector<LatLon> out;
    for (int64_t n : nds) {
        if (const LatLon *q = d.nodes.find(n)) out.push_back(*q);
    }
    return out;
}

// The sea, from the natural=coastline ways (closeCoast). They are joined end to start only: a coastline's way round is
// what says which side the sea is on, so none is turned. An open chain is a coast the page or the file cuts. A closed
// one with the land in it (counter-clockwise) is an island, one the other way round a water within the land (an
// atoll's lagoon, a sea with no outlet): each drawn in its colour over the sea, the larger first, so one inside another
// shows. With no open chain the page is sea if the largest closed one is an island, and land if it is a water.
static void seaFeatures(const Doc &d, std::vector<Feature> &out) {
    static const Style seaStyle = areaStyle(kSea, kWaterColor), islandStyle = {kSea, kLandColor, 0, 0, 0, 1, 1, 1, true, {}},
                       waterStyle = {kSea, kWaterColor, 0, 0, 0, 1, 1, 1, true, {}};   // (rank 1: over the sea)
    std::vector<const Way *> coast;
    for (const Way &w : d.ways)
        if (w.nds.size() >= 2 && w.tags.is("natural", "coastline")) coast.push_back(&w);
    if (coast.empty()) return;
    std::unordered_map<int64_t, size_t> startsAt;   // (a way by its first node)
    std::unordered_map<int64_t, char> endsAt;       // (the nodes ways end at)
    for (size_t i = 0; i < coast.size(); i++) startsAt.emplace(coast[i]->nds.front(), i), endsAt[coast[i]->nds.back()] = 1;
    std::vector<char> used(coast.size(), 0);
    Feature sea{&seaStyle, 0, false, {}, {}, {}, 0};
    sea.sea = true;
    double largest = 0;
    for (int pass = 0; pass < 2; pass++)   // (first the chains from their starts - a way no other ends at -, then the rings left)
        for (size_t i = 0; i < coast.size(); i++) {
            if (used[i] || (pass == 0 && endsAt.count(coast[i]->nds.front()))) continue;
            std::vector<int64_t> c = coast[i]->nds;
            used[i] = 1;
            while (c.front() != c.back()) {
                auto next = startsAt.find(c.back());
                if (next == startsAt.end() || used[next->second]) break;
                used[next->second] = 1;
                c.insert(c.end(), coast[next->second]->nds.begin() + 1, coast[next->second]->nds.end());
            }
            const bool closed = c.size() >= 4 && c.front() == c.back();
            std::vector<LatLon> pts = points(d, c);
            if (!closed) {
                if (pts.size() >= 2) sea.open.push_back(std::move(pts));
                continue;
            }
            if (pts.size() < 4) continue;
            double a = 0;   // (twice its area, east and north positive: counter-clockwise - the land in it - is positive)
            for (size_t k = 0; k + 1 < pts.size(); k++)
                a += (pts[k].lonDeg() - pts[0].lonDeg()) * (pts[k + 1].latDeg() - pts[0].latDeg()) - (pts[k + 1].lonDeg() - pts[0].lonDeg()) * (pts[k].latDeg() - pts[0].latDeg());
            if (fabs(a) > fabs(largest)) largest = a;
            out.push_back(Feature{a > 0 ? &islandStyle : &waterStyle, 0, false, {std::move(pts)}, {}, {}, 0});
        }
    sea.seaAround = largest > 0;
    if (!sea.open.empty() || sea.seaAround) out.push_back(std::move(sea));
}

// what is drawn of the document, as features
static void features(const Doc &d, std::vector<Feature> &out) {
    seaFeatures(d, out);
    // the administrative boundaries' ways, tagged or members of a boundary relation: each drawn once, at its most
    // important (lowest) level
    std::unordered_map<int64_t, int> boundary;
    auto addBoundary = [&](int64_t way, int level) {
        if (!adminStyle(level)) return;
        auto it = boundary.find(way);
        if (it == boundary.end() || level < it->second) boundary[way] = level;
    };
    for (const Relation &r : d.rels)
        if (r.tags.is("type", "boundary"))
            for (const Member &m : r.members)
                if (m.type == 'w') addBoundary(m.ref, adminLevel(r.tags));
    for (const Way &w : d.ways)
        if (adminLevel(w.tags)) addBoundary(w.id, adminLevel(w.tags));
    // (The list's room at once - a way gives one feature, one more as a boundary's line, a relation one: growing by
    // doubling, the list is in memory twice each time it grows, and its last growth was the most memory a PBF's
    // load took.)
    out.reserve(out.size() + d.ways.size() + boundary.size() + d.rels.size());
    for (const Way &w : d.ways) {
        bool closed = w.nds.size() >= 4 && w.nds.front() == w.nds.back();
        const bool early = w.early && !d.stale;   // (looked up when it was read)
        const Style *s = early ? w.style : classify(w.tags, closed, nullptr);
        if (s && s->layer == kBoundary) continue;   // (below, once)
        if (!s) continue;
        Feature f{s, layerOf(w.tags), yes(w.tags.get("bridge")), early ? std::move(w.lines) : runs(d, w.nds), {}, {}, 0};
        if (s->area && (f.nameKind = areaNameKind(w.tags))) f.name = labelName(w.tags);
        if (s->area && f.lines.size() > 1) {   // (an area with nodes missing: its points that are there, one ring)
            std::vector<LatLon> all;
            for (auto &r : f.lines) all.insert(all.end(), r.begin(), r.end());
            f.lines.assign(1, all);
        }
        f.lines.erase(std::remove_if(f.lines.begin(), f.lines.end(), [&](const std::vector<LatLon> &r) { return r.size() < (s->area ? 3u : 2u); }),
                      f.lines.end());
        if (!f.lines.empty()) out.push_back(std::move(f));
    }
    for (const auto &b : boundary) {
        const size_t *it = d.wayIndex.find(b.first);
        if (!it) continue;
        Feature f{adminStyle(b.second), 0, false, runs(d, d.ways[*it].nds), {}, {}, 0};
        if (!f.lines.empty()) out.push_back(std::move(f));
    }
    // multipolygons: their member ways joined into rings, filled even-odd (a courtyard a hole whatever its role)
    for (const Relation &r : d.rels) {
        if (!r.tags.is("type", "multipolygon")) continue;
        Tags t = r.tags;
        t.kv.emplace_back("area", "yes");   // (a pedestrian square as a multipolygon: an area)
        const Style *s = classify(t, true, nullptr);
        std::vector<int64_t> ways;
        for (const Member &m : r.members)
            if (m.type == 'w' && d.wayIndex.count(m.ref) && std::find(ways.begin(), ways.end(), m.ref) == ways.end()) ways.push_back(m.ref);
        // (an old-style one, with no tags of its own: the tags on its outer way. One with tags that are not drawn - a
        // nature reserve, a vineyard - is not its outer way's kind: a road around it made it a pedestrian square)
        if (!s && !ways.empty() && r.tags.kv.size() == 1) {
            for (const Member &m : r.members)
                if (m.type == 'w' && m.role == "outer" && d.wayIndex.count(m.ref)) {
                    Tags o = d.ways[*d.wayIndex.find(m.ref)].tags;
                    o.kv.emplace_back("area", "yes");
                    s = classify(o, true, nullptr);
                    break;
                }
        }
        if (!s || !s->area || ways.empty()) continue;
        std::vector<std::vector<int64_t>> pieces, closed, open;
        for (int64_t w : ways) pieces.push_back(d.ways[*d.wayIndex.find(w)].nds);
        joinChains(std::move(pieces), closed, open);
        Feature f{s, layerOf(r.tags), false, {}, {}, {}, 0};
        if ((f.nameKind = areaNameKind(r.tags))) f.name = labelName(r.tags);
        for (auto &c : closed) {
            std::vector<LatLon> ring = points(d, c);
            if (ring.size() >= 3) f.lines.push_back(std::move(ring));
        }
        for (auto &c : open) {
            std::vector<LatLon> chain = points(d, c);
            if (chain.size() >= 2) f.open.push_back(std::move(chain));
        }
        if (!f.lines.empty() || !f.open.empty()) out.push_back(std::move(f));
    }
}


// ---- placing the names (at load, once: every band and every scale draws the same) ----

namespace {

// A polyline measured along its length.
struct Polyline {
    std::vector<Pt> p;
    std::vector<double> s;   // (the distance along it to each point)
    explicit Polyline(std::vector<Pt> pts) : p(std::move(pts)) {
        s.assign(p.size(), 0);
        for (size_t i = 1; i < p.size(); i++) s[i] = s[i - 1] + std::hypot(p[i].x - p[i - 1].x, p[i].y - p[i - 1].y);
    }
    double length() const { return s.empty() ? 0 : s.back(); }
    Pt at(double d) const {
        size_t i = (size_t)(std::upper_bound(s.begin(), s.end(), d) - s.begin());
        if (i == 0) return p.front();
        if (i >= p.size()) return p.back();
        double t = s[i] > s[i - 1] ? (d - s[i - 1]) / (s[i] - s[i - 1]) : 0;
        return {p[i - 1].x + t * (p[i].x - p[i - 1].x), p[i - 1].y + t * (p[i].y - p[i - 1].y)};
    }
    // how far its points between d0 and d1 stray from the straight line between at(d0) and at(d1)
    double offChord(double d0, double d1) const {
        Pt a = at(d0), b = at(d1);
        double len = std::hypot(b.x - a.x, b.y - a.y), far = 0;
        if (len <= 0) return 1e300;
        for (size_t i = 0; i < p.size(); i++)
            if (s[i] > d0 && s[i] < d1) far = std::max(far, std::fabs((b.x - a.x) * (p[i].y - a.y) - (b.y - a.y) * (p[i].x - a.x)) / len);
        return far;
    }
};

// The boxes of the glyphs placed so far, in a grid: a new name may not overlap them.
struct Occupied {
    double cell;
    std::unordered_map<int64_t, std::vector<nd::Box>> grid;
    explicit Occupied(double c) : cell(c) {}
    int64_t key(int64_t i, int64_t j) const { return i * 1000003 + j; }
    template <class F> void cells(const nd::Box &b, F f) const {
        for (int64_t i = (int64_t)std::floor(b.x0 / cell); i <= (int64_t)std::floor(b.x1 / cell); i++)
            for (int64_t j = (int64_t)std::floor(b.y0 / cell); j <= (int64_t)std::floor(b.y1 / cell); j++) f(key(i, j));
    }
    bool free(const nd::Box &b) const {
        bool ok = true;
        cells(b, [&](int64_t k) {
            auto it = grid.find(k);
            if (it == grid.end()) return;
            for (const nd::Box &o : it->second)
                if (b.x0 < o.x1 && o.x0 < b.x1 && b.y0 < o.y1 && o.y0 < b.y1) ok = false;
        });
        return ok;
    }
    void add(const nd::Box &b) {
        cells(b, [&](int64_t k) { grid[k].push_back(b); });
    }
};

// a name's characters and their faces (one that has the character, else the name's own), advances at a size
struct Shaped {
    std::vector<uint32_t> cps;
    std::vector<plutovg_font_face_t *> faces;
    std::vector<float> adv;
    float length = 0;
};
bool shape(const std::string &name, float size, Shaped &out, bool italic = false) {   // (caller holds nf_lock)
    plutovg_font_face_t *base = nf_find_face("Noto Sans", 400, italic);
    if (!base) return false;
    for (size_t i = 0; i < name.size();) {
        uint32_t cp = nf_utf8_next(name, i);
        plutovg_font_face_t *f = base;
        if (cp != ' ' && !nf_has_glyph(base, cp))
            if (plutovg_font_face_t *g = nf_find_glyph_face("Noto Sans", 400, italic, cp)) f = g;
        float a = 0;
        plutovg_font_face_get_glyph_metrics(f, size, cp, &a, nullptr, nullptr);
        out.cps.push_back(cp), out.faces.push_back(f), out.adv.push_back(a);
        out.length += a;
    }
    return !out.cps.empty() && out.length > 0;
}

// a glyph's box for the overlap test: a square of its size around the middle of its advance, half a size above the baseline
nd::Box glyphBox(const Glyph &g, float adv) {
    float c = cosf(g.angle), s = sinf(g.angle), mx = adv / 2, my = -0.35f * g.size;
    float x = g.x + mx * c - my * s, y = g.y + mx * s + my * c, r = 0.5f * std::max(g.size, adv);
    return {x - r, y - r, x + r, y + r};
}

// A name wider than the room it has, broken at its spaces into two lines - three, if two are wider still - so that
// the longest line is as short as it can be: the spaces the lines end at (none: one line). "Blaha Lujza ter" on
// its square is "Blaha" over "Lujza ter", as on other maps.
std::vector<size_t> lineBreaks(const Shaped &sh, double width) {
    std::vector<size_t> ends, spaces;
    if (sh.length <= width) return ends;
    std::vector<float> to(sh.cps.size() + 1, 0);   // (the length before each glyph)
    for (size_t i = 0; i < sh.cps.size(); i++) {
        to[i + 1] = to[i] + sh.adv[i];
        if (sh.cps[i] == ' ' && i > 0 && i + 1 < sh.cps.size()) spaces.push_back(i);
    }
    float best = sh.length;
    for (size_t a : spaces) {
        const float longest = std::max(to[a], sh.length - to[a + 1]);
        if (longest < best) best = longest, ends = {a};
    }
    if (best > width && spaces.size() <= 32)   // (every pair of them tried: not of a name of a thousand words)
        for (size_t i = 0; i < spaces.size(); i++)
            for (size_t j = i + 1; j < spaces.size(); j++) {
                const size_t a = spaces[i], b = spaces[j];
                const float longest = std::max(to[a], std::max(to[b] - to[a + 1], sh.length - to[b + 1]));
                if (longest < best) best = longest, ends = {a, b};
            }
    return ends;
}

// Tries to place a name: its glyphs and their boxes; false if any box leaves the page or meets a placed one.
bool place(Label &l, const std::vector<float> &adv, double w, double h, const Occupied &occ, std::vector<nd::Box> &boxes) {
    boxes.clear();
    for (size_t i = 0; i < l.glyphs.size(); i++) {
        nd::Box b = glyphBox(l.glyphs[i], adv[i]);
        if (b.x0 < 0 || b.y0 < 0 || b.x1 > w || b.y1 > h || !occ.free(b)) return false;
        boxes.push_back(b);
    }
    return true;
}

// a placed name's box: its glyphs' boxes turned with them, with the halo (where its outlines are drawn)
void labelBox(Label &l) {   // (caller holds nf_lock)
    nd::Box b{1e30f, 1e30f, -1e30f, -1e30f};
    for (const Glyph &q : l.glyphs) {
        if (q.cp == ' ') continue;
        plutovg_rect_t e;
        plutovg_font_face_get_glyph_metrics(q.face, q.size, q.cp, nullptr, nullptr, &e);
        nd::Box t = nd::turnedBox(q.x, q.y, q.x + e.x, q.y + e.y, q.x + e.x + e.w, q.y + e.y + e.h, q.angle);
        b = {std::min(b.x0, t.x0), std::min(b.y0, t.y0), std::max(b.x1, t.x1), std::max(b.y1, t.y1)};
    }
    if (b.x0 > b.x1) b = {l.glyphs[0].x, l.glyphs[0].y, l.glyphs[0].x, l.glyphs[0].y};   // (spaces only)
    const float m = 0.15f * l.size;
    l.box = {b.x0 - m, b.y0 - m, b.x1 + m, b.y1 + m};
}
// its outlines as one path, at render (read from the faces' glyph caches, which take several threads at once)
void labelPath(const Label &l, plutovg_path_t *out, plutovg_path_t *g) {
    plutovg_path_reset(out);
    for (const Glyph &q : l.glyphs) {
        if (q.cp == ' ') continue;
        plutovg_path_reset(g);
        plutovg_font_face_get_glyph_path(q.face, q.size, 0, 0, q.cp, g);
        plutovg_matrix_t m;
        plutovg_matrix_init_translate(&m, q.x, q.y);
        plutovg_matrix_rotate(&m, q.angle);
        plutovg_path_add_path(out, g, &m);
    }
}

// the names of places: city .. square, at a node or an area's middle, horizontal; size: their size to a residential
// street's names
const char *placeKind(const Tags &t, float *size) {
    static const struct {
        const char *kind;
        float size;
    } table[] = {{"city", 5}, {"town", 4}, {"borough", 3}, {"suburb", 3}, {"village", 3}, {"quarter", 2.5f}, {"neighbourhood", 2},
                 {"square", 1.2f}, {"locality", 1.2f}, {"city_block", 1.2f}, {"hamlet", 1.5f}, {"isolated_dwelling", 1.2f}};
    const char *p = t.get("place");
    if (!p || labelName(t).empty()) return nullptr;
    for (const auto &e : table)
        if (!strcmp(p, e.kind)) return *size = e.size, p;
    return nullptr;
}

// The point of an area's rings (even-odd) on the page where its name goes, on a 16 x 16 grid over the part of their
// box on the page: far from their edges - for a name's box flat times as high as it is wide (1: a circle) the
// distances across count that much: a wide name goes where the area is wide. Of the points nearly as far as the
// farthest (nine tenths) the nearest to the area's middle, the mean of the grid's points in it. The user's: a name
// in the middle of its area. (The farthest, the first of equal ones, it was: left of the middle in a wide park, and
// at the wide end of a square that narrows - "Blaha Lujza ter" centred there ran 14 m over the road on its right
// with 36 m of the square free on its left.) false: no grid point is in it.
bool areaPoint(const std::vector<std::vector<Pt>> &rings, double w, double h, double flat, Pt &best, double &dist) {
    double x0 = 1e300, y0 = 1e300, x1 = -1e300, y1 = -1e300;
    for (const auto &r : rings)
        for (const Pt &p : r) x0 = std::min(x0, p.x), y0 = std::min(y0, p.y), x1 = std::max(x1, p.x), y1 = std::max(y1, p.y);
    x0 = std::max(x0, 0.0), y0 = std::max(y0, 0.0), x1 = std::min(x1, w), y1 = std::min(y1, h);
    if (!(x0 < x1 && y0 < y1)) return false;
    auto at = [&](int i, int j) { return Pt{x0 + (x1 - x0) * (i + 0.5) / 16, y0 + (y1 - y0) * (j + 0.5) / 16}; };
    double deep[256], mx = 0, my = 0, nearest = 1e300;   // (deep: -1 outside the area)
    int in = 0;
    dist = -1;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++) {
            const Pt q = at(i, j);
            bool inside = false;
            double d = std::min(std::min(q.x, w - q.x) * flat, std::min(q.y, h - q.y));   // (the page's edge too)
            for (const auto &r : rings)
                for (size_t k = 0, n = r.size(); k < n; k++) {
                    const Pt &a = r[k], &b = r[(k + 1) % n];
                    if ((a.y > q.y) != (b.y > q.y) && q.x < a.x + (q.y - a.y) * (b.x - a.x) / (b.y - a.y)) inside = !inside;
                    double dx = (b.x - a.x) * flat, dy = b.y - a.y, l = dx * dx + dy * dy, qx = (q.x - a.x) * flat;
                    double t = l > 0 ? std::max(0.0, std::min(1.0, (qx * dx + (q.y - a.y) * dy) / l)) : 0;
                    d = std::min(d, std::hypot(qx - t * dx, q.y - a.y - t * dy));
                }
            deep[i * 16 + j] = inside ? d : -1;
            if (inside) mx += q.x, my += q.y, in++, dist = std::max(dist, d);
        }
    if (!in) return false;
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++) {
            const Pt q = at(i, j);
            const double d = deep[i * 16 + j], m = std::hypot(q.x - mx / in, q.y - my / in);
            if (d >= 0 && d >= 0.9 * dist && m < nearest) nearest = m, best = q;
        }
    return true;
}

// An area's stretch on the horizontal line through a point: from the nearest edge on the point's left to the nearest
// on its right (a hole's too), the page's edges at most. false: the point is not in the area (even-odd).
bool spanAt(const std::vector<std::vector<Pt>> &rings, double x, double y, double w, double &left, double &right) {
    bool in = false;
    left = 0, right = w;
    for (const auto &r : rings)
        for (size_t k = 0, n = r.size(); k < n; k++) {
            const Pt &a = r[k], &b = r[(k + 1) % n];
            if ((a.y > y) == (b.y > y)) continue;
            const double c = a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y);
            if (c <= x) left = std::max(left, c), in = !in;
            else right = std::min(right, c);
        }
    return in;
}
// (its width there)
double widthAt(const std::vector<std::vector<Pt>> &rings, const Pt &at, double w) {
    double left, right;
    spanAt(rings, at.x, at.y, w, left, right);
    return right - left;
}

// Where an area's name has its middle on the row of the point areaPoint gave (a point of a grid: up to a 32nd of the
// area's box off): the middle of the area's stretch through the point. Where less of the name lies in the area
// there (a lake with a long arm, a square with a wing), the nearest to it of the quarter steps towards the point
// with the name in the area within 5 % of the best of them. lines: each line's length and baseline.
double nameMiddle(const std::vector<std::vector<Pt>> &rings, const Pt &at, const std::vector<std::pair<float, float>> &lines, float size, double w) {
    double left, right, in[5], best = 0;
    spanAt(rings, at.x, at.y, w, left, right);
    const double mid = (left + right) / 2;
    for (int t = 0; t < 5; t++) {   // (the share of the lines' boxes in the area: 12 x 3 points a line)
        const double x = mid + (at.x - mid) * t / 4;
        size_t n = 0;
        for (const auto &line : lines)
            for (int i = 0; i < 12; i++)
                for (int j = 0; j < 3; j++) {
                    double l, r;
                    n += spanAt(rings, x + line.first * ((i + 0.5) / 12 - 0.5), line.second - 0.7 * size * (j + 0.5) / 3, w, l, r);
                }
        if (t == 0 && n == 36 * lines.size()) return mid;   // (all of it: most names)
        in[t] = n / (36.0 * lines.size());
        best = std::max(best, in[t]);
    }
    for (int t = 0; t < 4; t++)
        if (in[t] >= best - 0.05) return mid + (at.x - mid) * t / 4;
    return at.x;
}

}   // namespace

// A place's name - a town's, a district's ... - and where it stands on the page.
struct Place {
    Pt at;
    std::string name;
    float size;
    uint32_t text;   // (grey for a town's, a district's ...: not taken for a street's name; a square's green, as a park's)
    bool square;         // (its letters slanted, as a park's)
    bool capital;        // (a country's: capital=yes)
    double population;   // (0 if not given)
    bool district;       // (a borough: a city's district, as large as a suburb's name)
};
// A named street on the page: its ways joined end to end.
struct Chain {
    const std::string *name;
    int rank;
    float size;
    Polyline line;
};
// What the names are placed from, of the document: taken before the items are built (gatherNames), as the document -
// its nodes above all - is not kept while they are.
struct NameSources {
    std::vector<Place> places;   // (the larger first)
    std::map<std::pair<std::string, const Style *>, std::vector<std::vector<int64_t>>> streets;   // (the chains' names: its keys)
    std::vector<Chain> chains;   // (the more important and longer first)
};
// The names' sizes on a page: whether a size is large enough to read at some zoom, and a residential street's names
// (base). Sets the factor a large page's names all grow by (o.labelScale).
struct NameSizes {
    double maxScale;
    float base;
    bool readable(float size) const { return size * maxScale >= kLabelMinPx; }
    bool any() const { return readable(1.5f * base); }   // (the largest: a suburb's, a main road's)
};
static NameSizes nameSizes(nitroosm &o) {
    // (a name no zoom of the viewers shows large enough to read - 3200 % of the page rendered at most 8192 pixels
    // long - is never drawn: not placed either, as on a huge page with no <bounds> a long road would carry thousands)
    const double maxScale = 32.0 * 8192 / std::max(o.w, o.h);
    // (the user's rule for large pages: at 1600 % of the viewers' full page - its long side 1024 .. 4096 pixels,
    // nv_vector_page_size - the smallest names, a path's, are 10 pixels at least; if not, every name grows by one factor;
    // at 800 % they came out twice too large)
    const double side = std::max(o.w, o.h), full = side < 1024 ? 1024 / side : side > 4096 ? 4096 / side : 1;
    o.labelScale = (float)std::min(kLabelMaxScale, std::max(1.0, 10 / (16 * full * kLabelMinM)));
    const float base = kLabelOfWidth * kResidentialPx * z17(o) * o.labelScale;   // (a residential street's names)
    return {maxScale, base};
}

// The places and the named streets of the document, on the page: all the names' placing needs of it.
static void gatherNames(nitroosm &o, const Doc &d, NameSources &ns) {
    const NameSizes sizes = nameSizes(o);
    if (!sizes.any()) return;
    auto readable = [&](float size) { return sizes.readable(size); };
    std::vector<Place> &places = ns.places;
    // places first: nodes, then ways and multipolygons at their box's middle
    auto addPlace = [&](const Pt &at, const Tags &t, float size) {
        // (a settlement's alone: among a city's parts it put a district's number - "VII. kerulet", counted - before the
        // name its people call the place by, "Erzsebetvaros", not counted: the user's)
        double population = 0;
        const bool settlement = t.is("place", "city") || t.is("place", "town") || t.is("place", "village") || t.is("place", "hamlet");
        if (const char *p = settlement ? t.get("population") : nullptr)
            for (; *p && population < 1e12; p++) {   // ("1312947"; "1 312 947" and "1,312,947" are written too)
                if (*p >= '0' && *p <= '9') population = population * 10 + (*p - '0');
                else if (*p != ' ' && *p != ',') break;
            }
        // (a country's capital stands out: its name larger by a zoom step's worth - there a step before the other
        // cities' -, and dark where theirs are grey)
        const bool capital = t.is("capital", "yes");
        places.push_back({at, std::string(labelName(t)), capital ? size * 1.4f : size, capital ? 0xff222222u : t.is("place", "square") ? 0xff46673bu : 0xff777777u, t.is("place", "square"), capital, population, t.is("place", "borough")});
    };
    for (const auto &n : d.nodeTags) {
        float size;
        const LatLon *q = d.nodes.find(n.first);
        if (q && placeKind(n.second, &size)) addPlace(project(*q, o.frame), n.second, size);
    }
    auto boxMiddle = [&](const std::vector<int64_t> &nds, Pt &c) {
        double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
        for (int64_t n : nds) {
            const LatLon *q = d.nodes.find(n);
            if (!q) continue;
            Pt p = project(*q, o.frame);
            x0 = std::min(x0, p.x), y0 = std::min(y0, p.y), x1 = std::max(x1, p.x), y1 = std::max(y1, p.y);
        }
        c = {(x0 + x1) / 2, (y0 + y1) / 2};
        return x0 <= x1;
    };
    for (const Way &w : d.ways) {
        float size;
        Pt c;
        if (placeKind(w.tags, &size) && boxMiddle(w.nds, c)) addPlace(c, w.tags, size);
    }
    // (a relation's: at its label node, else its admin centre, else the middle of its ways if all are in the file -
    // not of a few of a district's ways an export happened to hold)
    for (const Relation &r : d.rels) {
        float size;
        Pt c;
        if (!placeKind(r.tags, &size)) continue;
        const LatLon *mark = nullptr;
        for (const char *role : {"label", "admin_centre"})
            for (const Member &m : r.members)
                if (!mark && m.type == 'n' && m.role == role && d.nodes.count(m.ref)) mark = d.nodes.find(m.ref);
        if (mark) {
            addPlace(project(*mark, o.frame), r.tags, size);
            continue;
        }
        std::vector<int64_t> nds;
        bool all = true;
        for (const Member &m : r.members)
            if (m.type == 'w' && d.wayIndex.count(m.ref)) {
                const auto &v = d.ways[*d.wayIndex.find(m.ref)].nds;
                nds.insert(nds.end(), v.begin(), v.end());
            } else if (m.type == 'w')
                all = false;
        if (all && boxMiddle(nds, c)) addPlace(c, r.tags, size);
    }
    // (The larger first. Among one size - two cities, say - the one that matters more: a country's capital, then the
    // more populous; "Al Rayyan" took Doha's room and "Bawshar" Muscat's when the alphabet decided. Then a fixed order,
    // by name and place: which of two names that meet is kept did depend on the order nodeTags, a hash table, gives
    // its nodes in - another on Linux than on macOS.)
    std::stable_sort(places.begin(), places.end(), [](const Place &a, const Place &b) {
        if (a.size != b.size) return a.size > b.size;
        if (a.capital != b.capital) return a.capital;
        if (a.population != b.population) return a.population > b.population;
        if (a.district != b.district) return b.district;   // (a part's name, "Erzsebetvaros", before its district's number, "VII. kerulet": the user's)
        if (a.name != b.name) return a.name < b.name;
        return a.at.x != b.at.x ? a.at.x < b.at.x : a.at.y < b.at.y;
    });
    // streets: the named ways drawn as roads, by name and class, joined into chains; the more important and longer first
    auto &streets = ns.streets;
    for (const Way &w : d.ways) {
        const std::string_view name = labelName(w.tags);
        const Style *s = !name.empty() ? classify(w.tags, w.nds.size() >= 4 && w.nds.front() == w.nds.back(), nullptr) : nullptr;
        if (!s || s->layer != kRoad || s->area || s->track) continue;   // (a track's name is its line's: on every rail of it)
        streets[{std::string(name), s}].push_back(w.nds);
    }
    std::vector<Chain> &chains = ns.chains;
    for (auto &st : streets) {
        std::vector<std::vector<int64_t>> pieces;   // (they go as they are joined: the table keeps the names alone)
        pieces.swap(st.second);
        const Style *s = st.first.second;
        float size = std::max(kLabelMinM, kLabelOfWidth * s->width * z17(o)) * o.labelScale;
        if (!readable(size)) continue;
        std::vector<std::vector<int64_t>> closed, open;
        joinChains(std::move(pieces), closed, open);
        for (auto *set : {&closed, &open})
            for (auto &c : *set) {
                std::vector<Pt> pts;
                for (int64_t n : c) {
                    if (const LatLon *q = d.nodes.find(n)) pts.push_back(project(*q, o.frame));
                }
                if (pts.size() >= 2) chains.push_back({&st.first.first, s->rank, size, Polyline(std::move(pts))});
            }
    }
    std::sort(chains.begin(), chains.end(), [](const Chain &a, const Chain &b) {
        if (a.rank != b.rank) return a.rank > b.rank;
        if (a.line.length() != b.line.length()) return a.line.length() > b.line.length();
        return *a.name < *b.name;   // (a fixed order: the same placement every time)
    });
}

static void placeLabels(nitroosm &o, NameSources &ns) {
    const NameSizes sizes = nameSizes(o);
    if (!sizes.any()) return;
    auto readable = [&](float size) { return sizes.readable(size); };
    const float base = sizes.base;
    std::lock_guard<std::mutex> lock(nf_lock());
    Occupied occ(4 * base);
    std::vector<nd::Box> boxes;
    std::vector<Place> &places = ns.places;   // (places first)
    const std::vector<Chain> &chains = ns.chains;
    size_t glyphs = 0;
    for (Place &p : places) {
        Shaped sh;
        p.size *= base;
        if (glyphs >= o.maxGlyphs) break;
        if (!readable(p.size)) continue;
        if (!shape(p.name, p.size, sh, p.square)) continue;
        Label l;
        l.size = p.size;
        l.text = p.text;
        float x = (float)(p.at.x - sh.length / 2), y = (float)(p.at.y + 0.35f * p.size);
        for (size_t i = 0; i < sh.cps.size(); i++) {
            l.glyphs.push_back({sh.faces[i], sh.cps[i], x, y, 0, p.size});
            x += sh.adv[i];
        }
        if (!place(l, sh.adv, o.w, o.h, occ, boxes)) continue;
        for (const nd::Box &b : boxes) occ.add(b);
        labelBox(l);
        glyphs += l.glyphs.size();
        o.labels.push_back(std::move(l));
    }
    // the names of squares, parks and waters, in them (water first, then the larger): horizontal, where the area has
    // room for it near its middle (areaPoint, nameMiddle); in two or three lines if it is wider than the area there
    // (lineBreaks). Whether the name fits in the area is not looked at (the user's: a square's name runs
    // past it on other maps too; "Blaha Lujza ter", 142 m of letters on a square 104 m wide there, was left out)
    std::stable_sort(o.areaNames.begin(), o.areaNames.end(), [](const AreaName &a, const AreaName &b) {
        if ((a.kind == kNameWater) != (b.kind == kNameWater)) return a.kind == kNameWater;
        return a.size > b.size;
    });
    for (const AreaName &a : o.areaNames) {
        if (glyphs >= o.maxGlyphs) break;
        // (a square's and a park's alike, 1.2 times a street's name, green and slanted as a water's - an area's name,
        // apart from the streets' -: the user's. "Erzsebet ter", a park in the data, was twice a street's and green,
        // "Szabadsag ter" beside it, a square, 1.2 times and dark, both upright)
        float size = (a.kind == kNameWater ? 1.5f : 1.2f) * base;
        Pt at;
        double room;
        Shaped sh;
        if (!readable(size) || !areaPoint(a.rings, o.w, o.h, 1, at, room) || !shape(a.name, size, sh, true)) continue;
        std::vector<size_t> ends;
        std::vector<std::pair<float, float>> lines;   // (each line's length and baseline: the lines around the point)
        float widest = 0;
        auto lay = [&] {
            ends = lineBreaks(sh, widthAt(a.rings, at, o.w));
            lines.clear(), widest = 0;
            for (size_t line = 0, from = 0; line <= ends.size(); line++) {
                const size_t to = line < ends.size() ? ends[line] : sh.cps.size();
                float length = 0;
                for (size_t i = from; i < to; i++) length += sh.adv[i];
                lines.push_back({length, (float)(at.y + (0.35f + 1.15f * ((float)line - ends.size() / 2.0f)) * size)});
                widest = std::max(widest, length), from = to + 1;
            }
        };
        lay();
        // (the point again, for a box of the lines' shape - they were laid out for a circle's - and the lines for it)
        const float high = (1 + 1.15f * ends.size()) * size;
        if (widest > high && areaPoint(a.rings, o.w, o.h, high / widest, at, room)) lay();
        const double mid = nameMiddle(a.rings, at, lines, size, o.w);
        Label l;
        l.size = size;
        l.text = a.kind == kNameWater ? 0xff4d80b3 : 0xff46673b;
        std::vector<float> adv;   // (of the glyphs kept: the spaces the lines end at are not)
        for (size_t line = 0, from = 0; line <= ends.size(); line++) {   // (each line centred there)
            const size_t to = line < ends.size() ? ends[line] : sh.cps.size();
            float x = (float)(mid - lines[line].first / 2), y = lines[line].second;
            for (size_t i = from; i < to; i++) {
                l.glyphs.push_back({sh.faces[i], sh.cps[i], x, y, 0, size});
                adv.push_back(sh.adv[i]);
                x += sh.adv[i];
            }
            from = to + 1;
        }
        if (!place(l, adv, o.w, o.h, occ, boxes)) continue;
        for (const nd::Box &b : boxes) occ.add(b);
        labelBox(l);
        glyphs += l.glyphs.size();
        o.labels.push_back(std::move(l));
    }
    std::vector<AreaName>().swap(o.areaNames);
    // streets
    for (const Chain &c : chains) {
        if (glyphs >= o.maxGlyphs) break;
        const float size = c.size;
        const double spacing = 75 * size;   // (OSM Carto's: 750 pixels for 10 pixel text)
        Shaped sh;
        if (!shape(*c.name, size, sh)) continue;
        double len = c.line.length(), need = sh.length + 2 * size;
        if (need > len) continue;
        std::vector<double> at{len / 2};   // (the middle, then every spacing both ways)
        for (double k = spacing; len / 2 - k >= need / 2 || len / 2 + k <= len - need / 2; k += spacing) {
            if (len / 2 - k >= need / 2) at.push_back(len / 2 - k);
            if (len / 2 + k <= len - need / 2) at.push_back(len / 2 + k);
        }
        // (the name with its middle at mid along the street, if it fits there)
        auto tryAt = [&](double mid) {
            Pt m = c.line.at(mid);   // (off the page: no glyph of it could be on it)
            if (m.x < 0 || m.y < 0 || m.x > o.w || m.y > o.h) return false;
            double s0 = mid - sh.length / 2, s1 = mid + sh.length / 2;
            bool back = c.line.at(s1).x < c.line.at(s0).x;   // (it runs right to left there: walked backwards, upright)
            Label l;
            l.size = size;
            double pos = 0;
            float prev = 0;
            bool ok = true;
            // (a street straying less than a quarter of the letters' size from straight under the name: the name laid
            // straight, all its glyphs on one line; else glyph by glyph along the street, which with large letters
            // tilted them at every little kink)
            const bool straight = c.line.offChord(s0, s1) <= 0.25 * size;
            const Pt from = c.line.at(back ? s1 : s0), to = c.line.at(back ? s0 : s1);
            const float line = (float)std::atan2(to.y - from.y, to.x - from.x);
            for (size_t i = 0; i < sh.cps.size() && ok; i++) {
                Pt p;
                float ang;
                if (straight) p = {from.x + pos * cos(line), from.y + pos * sin(line)}, ang = line;
                else {
                    double a0 = back ? s1 - pos : s0 + pos, a1 = back ? s1 - pos - sh.adv[i] : s0 + pos + sh.adv[i];
                    Pt q = c.line.at(a1);
                    p = c.line.at(a0);
                    ang = (float)std::atan2(q.y - p.y, q.x - p.x);
                    if (sh.adv[i] <= 0) ang = prev;
                    if (i && std::fabs(std::remainder(ang - prev, 2 * M_PI)) > M_PI / 6) ok = false;   // (too sharp a bend)
                }
                prev = ang;
                // (the baseline a third of the size below the street's middle line: the letters centred on it)
                float ox = -0.35f * size * sinf(ang), oy = 0.35f * size * cosf(ang);
                l.glyphs.push_back({sh.faces[i], sh.cps[i], (float)p.x + ox, (float)p.y + oy, ang, size});
                pos += sh.adv[i];
            }
            if (!ok || !place(l, sh.adv, o.w, o.h, occ, boxes)) return false;
            for (const nd::Box &b : boxes) occ.add(b);
            labelBox(l);
            glyphs += l.glyphs.size();
            o.labels.push_back(std::move(l));
            return true;
        };
        // (where it meets another name or bends too sharply: moved along the street a size at a time, either way, up to
        // half the spacing; a short street crossed in its middle still gets its name)
        for (double mid : at) {
            for (int k = 0; (k + 1) / 2 * size <= spacing / 2; k++) {
                double m = mid + (k + 1) / 2 * size * (k & 1 ? 1 : -1);   // (mid, then a size further, a size back, ...)
                if (m >= need / 2 && m <= len - need / 2 && tryAt(m)) break;
            }
            if (glyphs >= o.maxGlyphs) break;
        }
    }
}

// A map across the antimeridian - Alaska with its Aleutian islands: -180 .. -122 and 172 .. 180 degrees - has its two
// parts at the two ends of a page as wide as the Earth, 294 empty degrees between them. Where its longitudes are cut
// in place of 180: the middle of the longest run of degrees with nothing drawn, if that is not the one around the
// antimeridian itself (as on every other map) and is 30 degrees at least (a map all the way round - Antarctica - has
// no better place for the cut than another). 1e9: not cut. What is east of the cut goes a turn west (Frame::cut):
// the islands at 172 degrees are at -188.
double antimeridianCut(const std::vector<Feature> &fs) {
    bool drawn[360] = {};
    for (const Feature &f : fs)
        for (const auto *lines : {&f.lines, &f.open})
            for (const auto &line : *lines)
                for (const LatLon &p : line) drawn[(int)std::min(359.0, std::max(0.0, p.lonDeg() + 180))] = true;   // (a longitude may be anything)
    int ends = 0, best = 0, at = 0;   // (the empty degrees at the two ends: the run around the antimeridian)
    for (int i = 0; i < 360 && !drawn[i]; i++) ends++;
    for (int i = 359; i >= 0 && !drawn[i]; i--) ends++;
    for (int i = 0, run = 0; i < 360; i++) {
        run = drawn[i] ? 0 : run + 1;
        if (run > best) best = run, at = i + 1 - run;
    }
    return best >= 30 && best > ends ? -180 + at + best / 2.0 : 1e9;
}

static nitroosm *load(const void *data, size_t len) {
    std::unique_ptr<Doc> whole(new Doc);
    Doc &doc = *whole;
    if (!readOsm((const char *)data, len, doc)) return nullptr;
    std::vector<Feature> fs;
    features(doc, fs);
    if (fs.empty()) return nullptr;
    double minlat = doc.minlat, minlon = doc.minlon, maxlat = doc.maxlat, maxlon = doc.maxlon;
    // (across the antimeridian? Not a page that states less than half the way round: it is looked for on the others.
    // Such a page's stated longitudes - all of them, -180 .. 180 - say nothing: they are what is drawn's.)
    const double cut = !doc.hasBounds || maxlon - minlon >= 180 ? antimeridianCut(fs) : 1e9;
    auto lonOf = [cut](double lon) { return lon > cut ? lon - 360 : lon; };
    if (cut < 1e9) minlon = -1e9, maxlon = 1e9;
    if (!doc.hasBounds) {   // (the box of what is drawn)
        minlat = minlon = 1e9, maxlat = maxlon = -1e9;
        for (const Feature &f : fs)
            for (const auto &line : f.lines)   // (an open chain has no page to be closed along: not in it)
                for (const LatLon &p : line) {
                    minlat = std::min(minlat, p.latDeg()), maxlat = std::max(maxlat, p.latDeg());
                    minlon = std::min(minlon, lonOf(p.lonDeg())), maxlon = std::max(maxlon, lonOf(p.lonDeg()));
                }
    } else {
        // (Stated, with sea on the page: cut to what is drawn in it, a twentieth of its longer side around it - what goes
        // is water alone. A country's extract states the box of its waters: Monaco's is 15 x 30 km of sea with the town,
        // 3 km of it, in a corner. A boundary's line is not in the box, it runs around those waters; a place's name is.
        // An export of a box has its roads across every edge, nothing is cut off it; and a page with no sea stays as
        // stated - a lone road across an empty box would leave a strip of it. Sea on the page: a point of a coast in
        // the stated box; a coast the file has somewhere else says nothing of this page.)
        double a0 = 1e9, b0 = 1e9, a1 = -1e9, b1 = -1e9;
        bool sea = false;
        auto add = [&](const LatLon &p) { a0 = std::min(a0, p.latDeg()), a1 = std::max(a1, p.latDeg()), b0 = std::min(b0, lonOf(p.lonDeg())), b1 = std::max(b1, lonOf(p.lonDeg())); };
        for (const Feature &f : fs) {
            if (f.style->layer == kBoundary) continue;
            const bool coast = f.style->layer == kSea;
            for (const auto *lines : {&f.lines, &f.open})
                for (const auto &line : *lines)
                    for (const LatLon &p : line) {
                        add(p);
                        if (coast && !sea) sea = p.latDeg() >= minlat && p.latDeg() <= maxlat && lonOf(p.lonDeg()) >= minlon && lonOf(p.lonDeg()) <= maxlon;
                    }
        }
        for (const auto &n : doc.nodeTags) {
            float size;
            const LatLon *q = doc.nodes.find(n.first);
            if (q && placeKind(n.second, &size)) add(*q);
        }
        const double k = std::max(0.01, std::cos((a0 + a1) / 2 * M_PI / 180)), around = 0.05 * std::max(a1 - a0, (b1 - b0) * k);   // (a degree of longitude is k of one of latitude)
        a0 = std::max(minlat, a0 - around), a1 = std::min(maxlat, a1 + around), b0 = std::max(minlon, b0 - around / k), b1 = std::min(maxlon, b1 + around / k);
        if ((sea || cut < 1e9) && a0 < a1 && b0 < b1) minlat = a0, maxlat = a1, minlon = b0, maxlon = b1;
    }
    if (!(minlon > -1e8 && maxlon < 1e8)) return nullptr;   // (cut, and nothing drawn but boundaries: no page)
    std::unique_ptr<nitroosm> o(new nitroosm);
    o->maxGlyphs = glyphBudget(doc.xmlBytes);   // (a gzip'd file: the unpacked size)
    o->frame = frameOf(minlat, minlon, maxlat, maxlon, &o->w, &o->h);
    o->frame.cut = cut;
    if (!(o->w > 0 && o->h > 0 && std::isfinite(o->w) && std::isfinite(o->h))) return nullptr;
    // (what the names are placed from is taken of the document now, and the document goes: its nodes and ways are not
    // kept while the items are built - the two together were the most memory a load took)
    NameSources names;
    gatherNames(*o, doc, names);
    whole.reset();
    size_t items = 0;   // (their room made at once: two of what has an edge under its line - a road, a path, a boundary)
    for (const Feature &f : fs) items += !f.style->area && f.style->edge >> 24 ? 2 : 1;
    if (items > UINT32_MAX) return nullptr;   // (Drawn numbers them in 32 bits)
    o->items.reserve(items);
    o->order.reserve(items);
    for (Feature &f : fs) {   // (a feature's points go as its items are made)
        addFeature(*o, f);
        std::vector<std::vector<LatLon>>().swap(f.lines);
        std::vector<std::vector<LatLon>>().swap(f.open);
    }
    std::vector<Feature>().swap(fs);
    const std::vector<Item> &built = o->items;
    std::stable_sort(o->order.begin(), o->order.end(), [&built](const Drawn &x, const Drawn &y) {
        const Item &a = built[x.item], &b = built[y.item];
        if (a.group != b.group) return a.group < b.group;
        if (a.group == kSea) return a.rank != b.rank ? a.rank < b.rank : a.size > b.size;   // (the sea, then what is in it)
        if (a.group == kLandcover) return a.size > b.size;
        if (a.layer != b.layer) return a.layer < b.layer;
        if (a.pass != b.pass) return a.pass < b.pass;
        return a.rank < b.rank;
    });
    placeLabels(*o, names);
    return o.release();
}

nitroosm *nitroosm_load(const void *data, size_t len) {
    try {   // (a C entry point: an allocation that fails on a huge file is "not a map", not an abort)
        return load(data, len);
    } catch (...) {
        return nullptr;
    }
}

void nitroosm_free(nitroosm *osm) { delete osm; }

void nitroosm_set_threads(int n) { gThreads = n > 0 ? n : 0; }

int nitroosm_pages(const nitroosm *osm) { return osm ? 1 : 0; }

void nitroosm_set_background(nitroosm *osm, int background) { (void)osm, (void)background; }

void nitroosm_size(const nitroosm *osm, int page, double *w, double *h) {
    *w = *h = 0;
    if (!osm || page != 0) return;
    *w = osm->w;
    *h = osm->h;
}

// A stroked item smaller than a pixel - most of a city's buildings and road pieces on a whole state's page - is not
// handed to plutovg (3 microseconds an item, half of it its stroker's round joins and caps): the area its stroke covers
// (the path widened by the stroke: area + perimeter * d / 2 + a disc of d a subpath; an open line's perimeter is twice
// its length) is spread evenly over its box widened by d / 2 and blended into the pixels that box overlaps. What a pixel
// gets is what plutovg's coverage would give it, to a few levels: the picture does not fade.

// (the target's pixels: premultiplied BGRA; rgba's colour unpremultiplied, its alpha times a)
static inline void blendPixel(uint8_t *p, uint32_t rgba, float a) {
    a = std::min(1.f, a * (rgba >> 24) / 255.0f);
    if (!(a > 0)) return;
    const float k = 1 - a;
    p[0] = (uint8_t)((rgba & 255) * a + p[0] * k + 0.5f);
    p[1] = (uint8_t)((rgba >> 8 & 255) * a + p[1] * k + 0.5f);
    p[2] = (uint8_t)((rgba >> 16 & 255) * a + p[2] * k + 0.5f);
    p[3] = (uint8_t)(255 * a + p[3] * k + 0.5f);
}

// covered pixels' worth spread over x0 .. x1, y0 .. y1 (pixels; a pixel or two across)
static void spread(uint8_t *bgra, int w, int h, size_t pitch, float x0, float y0, float x1, float y1, float covered, uint32_t rgba,
                   float alpha) {
    if (!(x1 > x0 && y1 > y0 && covered > 0)) return;
    const float density = std::min(1.f, covered / ((x1 - x0) * (y1 - y0)));
    const int ix0 = std::max(0, (int)std::floor(x0)), iy0 = std::max(0, (int)std::floor(y0));
    const int ix1 = std::min(w - 1, (int)std::ceil(x1) - 1), iy1 = std::min(h - 1, (int)std::ceil(y1) - 1);
    for (int y = iy0; y <= iy1; y++) {
        const float oy = std::min(y + 1.f, y1) - std::max((float)y, y0);
        if (oy <= 0) continue;
        uint8_t *row = bgra + (size_t)y * pitch;
        for (int x = ix0; x <= ix1; x++) {
            const float ox = std::min(x + 1.f, x1) - std::max((float)x, x0);
            if (ox > 0) blendPixel(row + (size_t)x * 4, rgba, alpha * ox * oy * density);
        }
    }
}

// a path's area (its closed subpaths', even-odd as they never overlap this small), its perimeter as a stroke widens it,
// its subpaths; in pixels
static void widening(const plutovg_path_t *path, double scale, double *area, double *perimeter, int *subpaths) {
    plutovg_path_iterator_t it;
    plutovg_path_iterator_init(&it, path);
    plutovg_point_t pts[3], start{0, 0}, cur{0, 0};
    double a = 0, sub = 0, len = 0, per = 0;
    int n = 0;
    bool open = false;
    auto end = [&](bool closed) {
        if (open) per += closed ? len : 2 * len, a += closed ? std::fabs(sub) / 2 : 0;
        open = false;
    };
    auto to = [&](plutovg_point_t q) {
        len += std::hypot(q.x - cur.x, q.y - cur.y), sub += (double)cur.x * q.y - (double)q.x * cur.y;
        cur = q;
    };
    while (plutovg_path_iterator_has_next(&it)) {
        switch (plutovg_path_iterator_next(&it, pts)) {
        case PLUTOVG_PATH_COMMAND_MOVE_TO:
            end(false);
            start = cur = pts[0], sub = len = 0, open = true, n++;
            break;
        case PLUTOVG_PATH_COMMAND_LINE_TO: to(pts[0]); break;
        case PLUTOVG_PATH_COMMAND_CUBIC_TO: to(pts[2]); break;   // (under a pixel: its chord)
        case PLUTOVG_PATH_COMMAND_CLOSE:
            to(start);
            end(true);
            break;
        }
    }
    end(false);
    *area = a * scale * scale, *perimeter = per * scale, *subpaths = n;
}

int nitroosm_render(nitroosm *osm, int page, uint8_t *bgra, int w, int h, size_t pitch, double scale, double x0, double y0,
                    int (*cancelled)(void *ctx), void *ctx) {
    if (!osm || page != 0 || !nd::renderArgs(w, h, pitch, scale)) return -1;
    nd::Target t(bgra, w, h, pitch, osm->paper);
    plutovg_canvas_t *c = t.canvas;
    plutovg_canvas_scale(c, (float)scale, (float)scale);
    plutovg_canvas_translate(c, (float)-x0, (float)-y0);
    double view[4] = {x0, y0, x0 + w / scale, y0 + h / scale};
    plutovg_canvas_set_line_cap(c, PLUTOVG_LINE_CAP_ROUND);
    plutovg_canvas_set_line_join(c, PLUTOVG_LINE_JOIN_ROUND);
    plutovg_canvas_set_fill_rule(c, PLUTOVG_FILL_RULE_EVEN_ODD);
    size_t n = 0;
    bool square = false;
    for (const Drawn &drawn : osm->order) {
        if ((++n & 255) == 0 && cancelled && cancelled(ctx)) return 1;
        const nd::Box &box = drawn.box;
        // (a pixel around its box: a stroke is drawn a pixel wide at least, its square caps' corners and a spread dot
        // reach past the half width the box has - a band leaving it out would miss that ink on its edge row)
        if (!nd::touches(view, box.x0, box.y0, box.x1, box.y1, 1 / scale)) continue;
        const Item &it = osm->items[drawn.item];
        const bool stroked = it.stroke >> 24;
        float alpha = it.alpha, period = 0, on = 0;
        int dashes = stroked ? (int)it.dash.size() : 0;
        for (int k = 0; k < dashes; k++) period += it.dash[k], on += k & 1 ? 0 : it.dash[k];
        if (dashes && period * scale < 2) {   // (dashes under two pixels: a lighter solid line, not millions of dashes)
            alpha *= period > 0 ? on / period : 1;
            dashes = 0;
        }
        if (it.fade) alpha *= std::max(0.3f, std::min(1.f, it.width * (float)scale));
        if (stroked && std::max(box.x1 - box.x0, box.y1 - box.y0) * scale < 1) {   // (under a pixel: spread)
            const float m = it.width / 2, d = std::max(it.width * (float)scale, 1.f);   // (the box has m around the path)
            const float gx0 = (float)((box.x0 + m - x0) * scale), gy0 = (float)((box.y0 + m - y0) * scale);
            const float gx1 = std::max(gx0 + 1e-3f, (float)((box.x1 - m - x0) * scale)), gy1 = std::max(gy0 + 1e-3f, (float)((box.y1 - m - y0) * scale));
            double area, perimeter;
            int subpaths;
            widening(it.path.get(), scale, &area, &perimeter, &subpaths);
            if (it.fill >> 24) spread(bgra, w, h, pitch, gx0, gy0, gx1, gy1, (float)area, it.fill, it.alpha);
            spread(bgra, w, h, pitch, gx0 - d / 2, gy0 - d / 2, gx1 + d / 2, gy1 + d / 2,
                   (float)(area + perimeter * d / 2 + subpaths * M_PI * d * d / 4), it.stroke, alpha);
            continue;
        }
        if (it.fill >> 24) {
            nd::setRgba(c, it.fill, it.alpha);
            plutovg_canvas_fill_path(c, it.path.get());
        }
        if (stroked) {
            if (!it.dash.empty() && !nd::within(view, box.x0, box.y0, box.x1, box.y1, scale)) continue;
            // (2 pixels wide at most: its caps square and its corners bevelled, as nitropdf draws such a stroke - a quarter
            // of the time, the round ones' arcs cannot be seen)
            if (square != it.width * scale <= 2) {
                square = !square;
                plutovg_canvas_set_line_cap(c, square ? PLUTOVG_LINE_CAP_SQUARE : PLUTOVG_LINE_CAP_ROUND);
                plutovg_canvas_set_line_join(c, square ? PLUTOVG_LINE_JOIN_BEVEL : PLUTOVG_LINE_JOIN_ROUND);
            }
            nd::setRgba(c, it.stroke, alpha);
            plutovg_canvas_set_line_width(c, std::max(it.width, (float)(1 / scale)));   // (a pixel at least)
            plutovg_canvas_set_dash(c, 0, dashes ? it.dash.data() : nullptr, dashes);
            plutovg_canvas_stroke_path(c, it.path.get());
        }
    }
    plutovg_canvas_set_line_cap(c, PLUTOVG_LINE_CAP_ROUND);
    plutovg_canvas_set_line_join(c, PLUTOVG_LINE_JOIN_ROUND);
    // the names: over everything, a white halo under the letters (kHaloMinPx); left out while too small to read
    // (kLabelMinPx)
    plutovg_canvas_set_fill_rule(c, PLUTOVG_FILL_RULE_NON_ZERO);
    plutovg_canvas_set_dash(c, 0, nullptr, 0);
    Path path = newPath(), glyph = newPath();
    for (const Label &l : osm->labels) {
        if ((++n & 255) == 0 && cancelled && cancelled(ctx)) return 1;
        if (l.size * scale < kLabelMinPx || !nd::touches(view, l.box.x0, l.box.y0, l.box.x1, l.box.y1)) continue;
        labelPath(l, path.get(), glyph.get());
        if (l.size * scale >= kHaloMinPx) {
            nd::setRgba(c, l.halo, 0.6f);
            plutovg_canvas_set_line_width(c, 0.15f * l.size);
            plutovg_canvas_stroke_path(c, path.get());
        }
        nd::setRgba(c, l.text);
        plutovg_canvas_fill_path(c, path.get());
    }
    return 0;
}
