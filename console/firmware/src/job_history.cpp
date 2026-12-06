#include "job_history.h"
#include "sdcard.h"
#include "spoolhard/psram_json_alloc.h"
#include "spoolhard/ring_log.h"
#include <algorithm>
#include <esp_random.h>
#include "spoolhard/serial_mirror.h"

JobHistory g_history;

namespace {
struct Lock {
    SemaphoreHandle_t m;
    explicit Lock(SemaphoreHandle_t mm) : m(mm) { xSemaphoreTakeRecursive(m, portMAX_DELAY); }
    ~Lock() { xSemaphoreGiveRecursive(m); }
};
constexpr size_t PACK_MIN_DEAD = 32;
}  // namespace

// ---------------------------------------------------------------- record

void JobRecord::toJson(JsonObject o) const {
    o["id"]       = id;
    o["printer"]  = printer;
    if (printer_name.length()) o["printer_name"] = printer_name;
    o["name"]     = name;
    o["plate"]    = plate;
    if (task_id.length()) o["task_id"] = task_id;
    if (job_key.length()) o["job_key"] = job_key;
    o["started_at"] = started_at;
    o["ended_at"]   = ended_at;
    o["status"]     = status;
    o["progress"]   = progress;
    o["est_s"]      = est_s;
    o["est_g"]      = est_g;
    JsonArray ta = o["tools"].to<JsonArray>();
    for (const auto& t : tools) {
        JsonObject j = ta.add<JsonObject>();
        j["t"]        = t.tool;
        j["spool"]    = t.spool;
        j["material"] = t.material;
        j["color"]    = t.color;
        j["unit"]     = t.ams_unit;
        j["slot"]     = t.slot;
        j["g"]        = t.grams;
        j["slicer_g"] = t.slicer_g;
        j["rate"]     = t.rate;
        j["cost"]     = t.cost;
    }
    o["g"]            = grams;
    o["cost"]         = cost;
    o["cost_partial"] = cost_partial;
    o["currency"]     = currency;
    o["preview"]      = preview;
    o["preview_small"] = preview_small;
    o["note"]         = note;
    o["edited"]       = edited;
    if (orig_json.length()) {
        JsonDocument inner;
        if (!deserializeJson(inner, orig_json)) o["orig"] = inner;
    }
}

bool JobRecord::fromJson(JsonObjectConst o) {
    id           = o["id"]       | "";
    printer      = o["printer"]  | "";
    printer_name = o["printer_name"] | "";
    name         = o["name"]     | "";
    plate        = o["plate"]    | -1;
    task_id      = o["task_id"]  | "";
    job_key      = o["job_key"]  | "";
    started_at   = o["started_at"] | 0u;
    ended_at     = o["ended_at"]   | 0u;
    status       = o["status"]   | "";
    progress     = o["progress"] | 0;
    est_s        = o["est_s"]    | -1;
    est_g        = o["est_g"]    | -1.f;
    tools.clear();
    for (JsonObjectConst j : o["tools"].as<JsonArrayConst>()) {
        JobTool t;
        t.tool     = j["t"]        | -1;
        t.spool    = j["spool"]    | "";
        t.material = j["material"] | "";
        t.color    = j["color"]    | "";
        t.ams_unit = j["unit"]     | -1;
        t.slot     = j["slot"]     | -1;
        t.grams    = j["g"]        | 0.f;
        t.slicer_g = j["slicer_g"] | -1.f;
        t.rate     = j["rate"]     | -1.f;
        t.cost     = j["cost"]     | -1.f;
        tools.push_back(t);
    }
    grams        = o["g"]        | 0.f;
    cost         = o["cost"]     | -1.f;
    cost_partial = o["cost_partial"] | false;
    currency     = o["currency"] | "";
    preview      = o["preview"]  | false;
    preview_small = o["preview_small"] | false;
    note         = o["note"]     | "";
    edited       = o["edited"]   | false;
    orig_json    = "";
    if (o["orig"].is<JsonObjectConst>()) serializeJson(o["orig"], orig_json);
    return id.length() > 0;
}

void JobRecord::recomputeTotals() {
    grams = 0.f;
    float c = 0.f;
    bool anyCost = false, missing = false;
    for (const auto& t : tools) {
        grams += t.grams;
        if (t.grams <= 0.f) continue;
        if (t.cost >= 0.f) { c += t.cost; anyCost = true; }
        else missing = true;
    }
    cost = anyCost ? c : -1.f;
    cost_partial = anyCost && missing;
}

// ---------------------------------------------------------------- store

JobHistory::JobHistory() { _mtx = xSemaphoreCreateRecursiveMutex(); }

String JobHistory::newId(uint32_t epoch) {
    char buf[16];
    snprintf(buf, sizeof(buf), "j%08lx%04lx", (unsigned long)epoch,
             (unsigned long)(esp_random() & 0xffff));
    return String(buf);
}

void JobHistory::begin(fs::FS& fs, const String& dir, bool isSd) {
    Lock lk(_mtx);
    _fs   = &fs;
    _dir  = dir;
    _path = dir + "/jobs.jsonl";
    _isSd = isSd;
    {
        SdLock sdl(5000);
        if (sdl && !_fs->exists(_dir.c_str())) _fs->mkdir(_dir.c_str());
        // Crash recovery for _pack(), same rule as SpoolStore::_recoverPack.
        String tmp = _path + ".tmp";
        if (sdl && _fs->exists(tmp.c_str())) {
            if (_fs->exists(_path.c_str())) _fs->remove(tmp.c_str());
            else _fs->rename(tmp.c_str(), _path.c_str());
        }
    }
    _rebuild();
    Serial.printf("[History] %u jobs in %s (%u dead lines)\n",
                  (unsigned)_idx.size(), _path.c_str(), (unsigned)_dead);
    if (_dead >= PACK_MIN_DEAD && _dead >= _idx.size()) _pack();
}

void JobHistory::_rebuild() {
    _idx.clear();
    _dead = 0;
    if (!_fs) return;
    SdLock sdl(5000);
    if (!sdl) { Serial.println("[History] rebuild: SD busy"); return; }
    File f = _fs->open(_path.c_str(), "r");
    if (!f) return;
    JsonDocument doc(&g_psramJsonAlloc);
    while (f.available()) {
        size_t start = f.position();
        String line = f.readStringUntil('\n');
        if (line.length() == 0) break;
        if (line.startsWith("x ")) { _dead++; continue; }
        doc.clear();
        if (deserializeJson(doc, line)) { _dead++; continue; }
        const char* id = doc["id"] | "";
        if (!*id) { _dead++; continue; }
        // A duplicate id means an older line wasn't tombstoned (power loss
        // between append and tombstone): the later line wins.
        auto it = _idx.find(id);
        if (it != _idx.end()) _dead++;
        _idx[id] = Idx{start, doc["started_at"] | 0u};
    }
    f.close();
    _gen++;
}

bool JobHistory::_readAt(size_t off, JobRecord& out) {
    if (!_fs) return false;
    SdLock sdl(1000);
    if (!sdl) return false;
    File f = _fs->open(_path.c_str(), "r");
    if (!f) return false;
    if (!f.seek(off)) { f.close(); return false; }
    String line = f.readStringUntil('\n');
    f.close();
    if (line.startsWith("x ")) return false;
    JsonDocument doc(&g_psramJsonAlloc);
    if (deserializeJson(doc, line)) return false;
    return out.fromJson(doc.as<JsonObjectConst>());
}

bool JobHistory::_append(const JobRecord& rec, size_t& off) {
    if (!_fs) return false;
    JsonDocument doc(&g_psramJsonAlloc);
    rec.toJson(doc.to<JsonObject>());
    String line;
    serializeJson(doc, line);
    line += '\n';
    SdLock sdl(1000);
    if (!sdl) return false;
    File f = _fs->open(_path.c_str(), "a");
    if (!f) f = _fs->open(_path.c_str(), "w");
    if (!f) return false;
    off = f.size();
    size_t n = f.print(line);
    f.close();
    return n == line.length();
}

bool JobHistory::_tombstone(size_t off) {
    if (!_fs) return false;
    SdLock sdl(1000);
    if (!sdl) return false;
    File f = _fs->open(_path.c_str(), "r+");
    if (!f) return false;
    if (!f.seek(off)) { f.close(); return false; }
    f.print("x ");
    f.close();
    return true;
}

bool JobHistory::upsert(JobRecord& rec) {
    Lock lk(_mtx);
    if (!_fs) return false;
    if (rec.id.isEmpty()) rec.id = newId(rec.started_at);
    // Append first, then tombstone the old line: a failed append must not
    // lose the existing record.
    size_t off;
    if (!_append(rec, off)) {
        dlog("history", "append failed for %s", rec.id.c_str());
        return false;
    }
    auto it = _idx.find(rec.id);
    if (it != _idx.end()) {
        if (_tombstone(it->second.off)) _dead++;
    }
    _idx[rec.id] = Idx{off, rec.started_at};
    _gen++;
    return true;
}

bool JobHistory::get(const String& id, JobRecord& out) {
    Lock lk(_mtx);
    auto it = _idx.find(id);
    if (it == _idx.end()) return false;
    return _readAt(it->second.off, out);
}

bool JobHistory::remove(const String& id) {
    Lock lk(_mtx);
    auto it = _idx.find(id);
    if (it == _idx.end()) return false;
    if (!_tombstone(it->second.off)) return false;
    _idx.erase(it);
    _dead++;
    {
        SdLock sdl(1000);
        if (sdl) {
            for (bool small : {false, true}) {
                String p = previewPath(id, small);
                if (_fs->exists(p.c_str())) _fs->remove(p.c_str());
            }
        }
    }
    _gen++;
    return true;
}

size_t JobHistory::count() {
    Lock lk(_mtx);
    return _idx.size();
}

std::vector<JobRecord> JobHistory::list(size_t offset, size_t limit) {
    Lock lk(_mtx);
    std::vector<std::pair<uint32_t, std::pair<String, size_t>>> order;
    order.reserve(_idx.size());
    for (const auto& kv : _idx) order.push_back({kv.second.started, {kv.first, kv.second.off}});
    std::sort(order.begin(), order.end(), [](const auto& a, const auto& b) {
        if (a.first != b.first) return a.first > b.first;
        return a.second.first > b.second.first;
    });
    std::vector<JobRecord> out;
    for (size_t i = offset; i < order.size() && out.size() < limit; ++i) {
        JobRecord r;
        if (_readAt(order[i].second.second, r)) out.push_back(std::move(r));
    }
    return out;
}

void JobHistory::forEach(const std::function<void(const JobRecord&)>& fn) {
    Lock lk(_mtx);
    if (!_fs) return;
    // Read the file in one pass (seeking per record would re-open it per
    // job). Lines that aren't the live version of their id are skipped.
    SdLock sdl(2000);
    if (!sdl) return;
    File f = _fs->open(_path.c_str(), "r");
    if (!f) return;
    JsonDocument doc(&g_psramJsonAlloc);
    JobRecord r;
    while (f.available()) {
        size_t start = f.position();
        String line = f.readStringUntil('\n');
        if (line.length() == 0) break;
        if (line.startsWith("x ")) continue;
        doc.clear();
        if (deserializeJson(doc, line)) continue;
        const char* id = doc["id"] | "";
        auto it = _idx.find(id);
        if (it == _idx.end() || it->second.off != start) continue;
        if (r.fromJson(doc.as<JsonObjectConst>())) fn(r);
    }
    f.close();
}

bool JobHistory::findRunning(const String& printer, JobRecord& out) {
    Lock lk(_mtx);
    bool found = false;
    uint32_t best = 0;
    // Few records are ever "running" (at most one per printer); a full pass
    // is fine at the rate this is called (print start / boot).
    forEach([&](const JobRecord& r) {
        if (r.status == "running" && r.printer == printer &&
            (!found || r.started_at >= best)) {
            out = r; best = r.started_at; found = true;
        }
    });
    return found;
}

String JobHistory::previewPath(const String& id, bool small) const {
    return _dir + "/" + id + (small ? "_s.png" : ".png");
}

bool JobHistory::savePreview(const String& id, bool small, const uint8_t* data, size_t len) {
    Lock lk(_mtx);
    if (!_fs || !data || !len) return false;
    String p = previewPath(id, small);
    SdLock sdl(2000);
    if (!sdl) return false;
    File f = _fs->open(p.c_str(), "w");
    if (!f) return false;
    size_t n = f.write(data, len);
    f.close();
    if (n != len) { _fs->remove(p.c_str()); return false; }
    return true;
}

bool JobHistory::hasPreviewFile(const String& id, bool small) {
    Lock lk(_mtx);
    if (!_fs) return false;
    SdLock sdl(500);
    return sdl && _fs->exists(previewPath(id, small).c_str());
}

bool JobHistory::_pack() {
    if (!_fs) return false;
    String tmp = _path + ".tmp";
    std::vector<size_t> liveOffs;
    liveOffs.reserve(_idx.size());
    for (const auto& kv : _idx) liveOffs.push_back(kv.second.off);
    std::sort(liveOffs.begin(), liveOffs.end());
    {
        SdLock sdl(5000);
        if (!sdl) return false;
        File in = _fs->open(_path.c_str(), "r");
        if (!in) return false;
        File out = _fs->open(tmp.c_str(), "w");
        if (!out) { in.close(); return false; }
        while (in.available()) {
            size_t start = in.position();
            String line = in.readStringUntil('\n');
            if (line.length() == 0) break;
            if (line.startsWith("x ")) continue;
            // Keep only the live line of each id.
            if (!std::binary_search(liveOffs.begin(), liveOffs.end(), start)) continue;
            out.print(line);
            out.print('\n');
        }
        in.close();
        out.close();
        _fs->remove(_path.c_str());
        _fs->rename(tmp.c_str(), _path.c_str());
    }
    _rebuild();
    Serial.printf("[History] compacted: %u jobs\n", (unsigned)_idx.size());
    return true;
}
