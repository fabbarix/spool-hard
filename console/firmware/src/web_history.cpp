// Print history + locale HTTP API.
//
//   GET    /api/locale                      {tz, tz_name, currency, now, clock_set, last_sync}
//   POST   /api/locale                      {tz?, tz_name?, currency?}
//   GET    /api/history?offset=&limit=      {total, offset, limit, currency, rows:[JobRecord]}
//   GET    /api/history/summary             totals, per-status, per-month, per-material
//   GET    /api/history/<id>                JobRecord
//   POST   /api/history/<id>                edit {name?, note?, status?, tools?:[{t, spool?, g?, cost?}],
//                                           adjust_spools?: bool}
//   DELETE /api/history/<id>[?adjust_spools=1]
//   GET    /api/history/<id>/preview[?small=1]   image/png
//   POST   /api/history/prune               {before: epoch} -> {removed, more}
//                                           drops ended jobs that started before `before`
//
// adjust_spools (decision 1B, "ask each time"): when true, the grams a
// change takes off a spool are returned to it (consumed_since_* reduced)
// and grams moved to another spool are billed there. Running jobs cannot
// be edited or deleted (409): the live tracker owns them until they end.
#include "web_history.h"
#include "job_history.h"
#include "locale_config.h"
#include "store.h"
#include "sdcard.h"
#include <LittleFS.h>
#include <SD.h>
#include <time.h>
#include <map>
#include <memory>
#include "spoolhard/auth.h"
#include "spoolhard/path_route.h"
#include "spoolhard/psram_json_alloc.h"
#include "spoolhard/ring_log.h"
#include "spoolhard/serial_mirror.h"

extern SpoolStore g_store;

namespace {

constexpr size_t kMaxBody = 16 * 1024;

// Same contract as ConsoleWebServer::_accumulateBody: collect a possibly
// multi-chunk body into req->_tempObject (PSRAM, NUL-terminated).
bool accumulate(AsyncWebServerRequest* req, uint8_t* data, size_t len,
                size_t index, size_t total) {
    if (index == 0) {
        if (total == 0 || total > kMaxBody) {
            req->send(total ? 413 : 400, "application/json",
                      total ? "{\"error\":\"body too large\"}" : "{\"error\":\"empty body\"}");
            return false;
        }
        req->_tempObject = heap_caps_malloc(total + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!req->_tempObject) {
            req->send(507, "application/json", "{\"error\":\"out of memory\"}");
            return false;
        }
    }
    if (!req->_tempObject || index + len > total) return false;
    memcpy((uint8_t*)req->_tempObject + index, data, len);
    if (index + len < total) return false;
    ((char*)req->_tempObject)[total] = 0;
    return true;
}

void sendJson(AsyncWebServerRequest* req, int code, JsonDocument& doc) {
    String out;
    serializeJson(doc, out);
    req->send(code, "application/json", out);
}

void sendErr(AsyncWebServerRequest* req, int code, const char* msg) {
    JsonDocument d;
    d["error"] = msg;
    sendJson(req, code, d);
}

// Move `grams` of billed consumption onto (positive) or off (negative)
// a spool. consumed_* never go below zero.
void billSpool(const String& id, float grams) {
    if (id.isEmpty() || grams == 0.f) return;
    SpoolRecord sp;
    if (!g_store.findById(id, sp)) return;
    sp.consumed_since_add    = fmaxf(0.f, sp.consumed_since_add + grams);
    sp.consumed_since_weight = fmaxf(0.f, sp.consumed_since_weight + grams);
    g_store.upsert(sp);
    dlog("history", "spool %s %+.2fg (history edit)", id.c_str(), grams);
}

String origSnapshot(const JobRecord& r) {
    JsonDocument d;
    d["name"]   = r.name;
    d["status"] = r.status;
    d["g"]      = r.grams;
    d["cost"]   = r.cost;
    JsonArray ta = d["tools"].to<JsonArray>();
    for (const auto& t : r.tools) {
        JsonObject j = ta.add<JsonObject>();
        j["t"] = t.tool; j["spool"] = t.spool; j["g"] = t.grams; j["cost"] = t.cost;
    }
    String s;
    serializeJson(d, s);
    return s;
}

float spoolRate(const String& id) {
    SpoolRecord sp;
    if (id.isEmpty() || !g_store.findById(id, sp)) return -1.f;
    if (sp.price < 0.f || sp.weight_advertised <= 0) return -1.f;
    return sp.price / (float)sp.weight_advertised;
}

void handleList(AsyncWebServerRequest* req) {
    if (!SpoolhardAuth::requireAuth(req)) return;
    if (!g_history.ready()) { sendErr(req, 503, "history unavailable"); return; }
    size_t offset = req->hasParam("offset") ? req->getParam("offset")->value().toInt() : 0;
    size_t limit  = req->hasParam("limit")  ? req->getParam("limit")->value().toInt()  : 50;
    if (limit == 0 || limit > 200) limit = 50;
    auto rows = g_history.list(offset, limit);
    JsonDocument doc(&g_psramJsonAlloc);
    doc["total"]    = g_history.count();
    doc["offset"]   = offset;
    doc["limit"]    = limit;
    doc["currency"] = LocaleConfig::currency();
    JsonArray arr = doc["rows"].to<JsonArray>();
    for (const auto& r : rows) r.toJson(arr.add<JsonObject>());
    sendJson(req, 200, doc);
}

void handleSummary(AsyncWebServerRequest* req) {
    if (!SpoolhardAuth::requireAuth(req)) return;
    if (!g_history.ready()) { sendErr(req, 503, "history unavailable"); return; }
    struct Bucket { uint32_t n = 0, secs = 0, costed = 0; float g = 0, c = 0; };
    Bucket all;
    std::map<String, uint32_t> byStatus;
    std::map<String, Bucket> byMonth;
    std::map<String, float> byMaterial;
    g_history.forEach([&](const JobRecord& r) {
        uint32_t secs = (r.ended_at > r.started_at && r.started_at) ? r.ended_at - r.started_at : 0;
        all.n++; all.secs += secs; all.g += r.grams;
        if (r.cost >= 0.f) { all.c += r.cost; all.costed++; }
        byStatus[r.status]++;
        if (r.started_at) {
            time_t t = (time_t)r.started_at;
            struct tm lt;
            localtime_r(&t, &lt);
            char key[8];
            snprintf(key, sizeof(key), "%04d-%02d", lt.tm_year + 1900, lt.tm_mon + 1);
            Bucket& b = byMonth[key];
            b.n++; b.secs += secs; b.g += r.grams;
            if (r.cost >= 0.f) { b.c += r.cost; b.costed++; }
        }
        for (const auto& t : r.tools) {
            byMaterial[t.material.length() ? t.material : String("?")] += t.grams;
        }
    });
    JsonDocument doc(&g_psramJsonAlloc);
    doc["currency"] = LocaleConfig::currency();
    doc["prints"]   = all.n;
    doc["seconds"]  = all.secs;
    doc["grams"]    = all.g;
    doc["cost"]     = all.c;
    doc["costed"]   = all.costed;
    JsonObject st = doc["by_status"].to<JsonObject>();
    for (const auto& kv : byStatus) st[kv.first] = kv.second;
    JsonArray months = doc["months"].to<JsonArray>();
    for (const auto& kv : byMonth) {
        JsonObject m = months.add<JsonObject>();
        m["month"] = kv.first; m["prints"] = kv.second.n; m["seconds"] = kv.second.secs;
        m["grams"] = kv.second.g; m["cost"] = kv.second.c; m["costed"] = kv.second.costed;
    }
    JsonObject mat = doc["by_material"].to<JsonObject>();
    for (const auto& kv : byMaterial) mat[kv.first] = kv.second;
    sendJson(req, 200, doc);
}

void handleGet(AsyncWebServerRequest* req) {
    if (!SpoolhardAuth::requireAuth(req)) return;
    String id = spoolhard::pathArg(req, "/api/history/");
    JobRecord r;
    if (!g_history.get(id, r)) { sendErr(req, 404, "not found"); return; }
    JsonDocument doc(&g_psramJsonAlloc);
    r.toJson(doc.to<JsonObject>());
    sendJson(req, 200, doc);
}

void handlePreview(AsyncWebServerRequest* req) {
    if (!SpoolhardAuth::requireAuth(req)) return;
    String id = spoolhard::pathArg(req, "/api/history/", "/preview");
    bool small = req->hasParam("small");
    JobRecord r;
    if (!g_history.get(id, r) || !(small ? r.preview_small : r.preview)) {
        sendErr(req, 404, "no preview");
        return;
    }
    String path = g_history.previewPath(id, small);
    // Previews are tiny (≤ ~10 KB): read whole under the lock, send from
    // PSRAM, so no SD access happens later on the AsyncTCP send path.
    std::shared_ptr<uint8_t> buf;
    size_t n = 0;
    {
        SdLock l(1000);
        if (!l) { sendErr(req, 503, "storage busy"); return; }
        fs::FS& fs = g_history.isSd() ? (fs::FS&)SD : (fs::FS&)LittleFS;
        File f = fs.open(path.c_str(), "r");
        if (!f) { sendErr(req, 404, "no preview"); return; }
        n = f.size();
        if (n == 0 || n > 256 * 1024) { f.close(); sendErr(req, 404, "no preview"); return; }
        uint8_t* p = (uint8_t*)heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!p) { f.close(); sendErr(req, 507, "out of memory"); return; }
        buf.reset(p, heap_caps_free);
        size_t got = f.read(p, n);
        f.close();
        if (got != n) { sendErr(req, 500, "read failed"); return; }
    }
    AsyncWebServerResponse* resp = req->beginResponse("image/png", n,
        [buf, n](uint8_t* out, size_t maxLen, size_t index) -> size_t {
            if (index >= n) return 0;
            size_t k = std::min(maxLen, n - index);
            memcpy(out, buf.get() + index, k);
            return k;
        });
    // Content never changes for a given id.
    resp->addHeader("Cache-Control", "private, max-age=31536000, immutable");
    req->send(resp);
}

void handleEdit(AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
    if (index == 0 && !SpoolhardAuth::requireAuth(req)) return;
    if (!accumulate(req, data, len, index, total)) return;
    String id = spoolhard::pathArg(req, "/api/history/");
    JobRecord r;
    if (!g_history.get(id, r)) { sendErr(req, 404, "not found"); return; }
    if (r.status == "running") { sendErr(req, 409, "job is still printing"); return; }
    JsonDocument body(&g_psramJsonAlloc);
    if (deserializeJson(body, (const char*)req->_tempObject, total)) {
        sendErr(req, 400, "invalid JSON");
        return;
    }
    const bool adjust = body["adjust_spools"] | false;
    if (!r.edited) r.orig_json = origSnapshot(r);

    if (body["name"].is<const char*>())   r.name = body["name"].as<String>();
    if (body["note"].is<const char*>())   r.note = body["note"].as<String>();
    if (body["status"].is<const char*>()) {
        String s = body["status"].as<String>();
        if (s != "finished" && s != "failed" && s != "cancelled" && s != "interrupted") {
            sendErr(req, 400, "bad status");
            return;
        }
        r.status = s;
    }
    if (body["tools"].is<JsonArrayConst>()) {
        for (JsonObjectConst jt : body["tools"].as<JsonArrayConst>()) {
            int t = jt["t"] | -1;
            JobTool* tool = nullptr;
            for (auto& x : r.tools) if (x.tool == t) { tool = &x; break; }
            if (!tool) { sendErr(req, 400, "unknown tool"); return; }
            const String oldSpool = tool->spool;
            const float  oldG     = tool->grams;
            if (jt["spool"].is<const char*>()) {
                String ns = jt["spool"].as<String>();
                SpoolRecord sp;
                if (ns.length() && !g_store.findById(ns, sp)) {
                    sendErr(req, 400, "unknown spool");
                    return;
                }
                if (ns != tool->spool) {
                    tool->spool = ns;
                    if (ns.length()) {
                        tool->material = sp.material_type;
                        tool->color    = sp.color_code;
                    }
                    tool->rate = spoolRate(ns);   // new spool, new price snapshot
                }
            }
            if (!jt["g"].isNull()) {
                float g = jt["g"].as<float>();
                if (g < 0.f || g > 100000.f) { sendErr(req, 400, "bad grams"); return; }
                tool->grams = g;
            }
            // Explicit cost override wins; null/absent recomputes.
            if (jt["cost"].is<float>() || jt["cost"].is<int>()) {
                tool->cost = jt["cost"].as<float>();
            } else {
                tool->cost = tool->rate >= 0.f ? tool->grams * tool->rate : -1.f;
            }
            if (adjust) {
                if (oldSpool == tool->spool) {
                    billSpool(tool->spool, tool->grams - oldG);
                } else {
                    billSpool(oldSpool, -oldG);
                    billSpool(tool->spool, tool->grams);
                }
            }
        }
        r.recomputeTotals();
    }
    r.edited = true;
    if (!g_history.upsert(r)) { sendErr(req, 500, "save failed"); return; }
    JsonDocument doc(&g_psramJsonAlloc);
    r.toJson(doc.to<JsonObject>());
    sendJson(req, 200, doc);
}

void handleDelete(AsyncWebServerRequest* req) {
    if (!SpoolhardAuth::requireAuth(req)) return;
    String id = spoolhard::pathArg(req, "/api/history/");
    JobRecord r;
    if (!g_history.get(id, r)) { sendErr(req, 404, "not found"); return; }
    if (r.status == "running") { sendErr(req, 409, "job is still printing"); return; }
    const bool adjust = req->hasParam("adjust_spools") &&
                        req->getParam("adjust_spools")->value() != "0";
    if (!g_history.remove(id)) { sendErr(req, 500, "delete failed"); return; }
    if (adjust) for (const auto& t : r.tools) billSpool(t.spool, -t.grams);
    dlog("history", "deleted job %s (%s)%s", id.c_str(), r.name.c_str(),
         adjust ? ", grams returned to spools" : "");
    req->send(200, "application/json", "{\"ok\":true}");
}

void handlePrune(AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
    if (index == 0 && !SpoolhardAuth::requireAuth(req)) return;
    if (!accumulate(req, data, len, index, total)) return;
    JsonDocument body;
    if (deserializeJson(body, (const char*)req->_tempObject, total)) {
        sendErr(req, 400, "invalid JSON");
        return;
    }
    const uint32_t before = body["before"] | 0u;
    if (before == 0) { sendErr(req, 400, "before required"); return; }
    // Collect first: remove() must not run inside forEach (it rewrites the index).
    std::vector<String> ids;
    g_history.forEach([&](const JobRecord& r) {
        if (r.status != "running" && r.started_at && r.started_at < before) ids.push_back(r.id);
    });
    // Bounded per request (each remove is a few SD writes on AsyncTCP);
    // the client repeats while `more` is true.
    constexpr size_t kBatch = 100;
    size_t removed = 0;
    for (size_t i = 0; i < ids.size() && i < kBatch; ++i) if (g_history.remove(ids[i])) removed++;
    dlog("history", "pruned %u jobs started before %lu", (unsigned)removed, (unsigned long)before);
    JsonDocument d;
    d["removed"] = removed;
    d["more"]    = ids.size() > kBatch;
    sendJson(req, 200, d);
}

void handleLocaleGet(AsyncWebServerRequest* req) {
    if (!SpoolhardAuth::requireAuth(req)) return;
    JsonDocument d;
    d["tz"]        = LocaleConfig::tz();
    d["tz_name"]   = LocaleConfig::tzName();
    d["currency"]  = LocaleConfig::currency();
    d["now"]       = LocaleConfig::nowEpoch();
    d["clock_set"] = LocaleConfig::clockSet();
    d["last_sync"] = LocaleConfig::lastSync();
    d["history_storage"] = g_history.ready() ? (g_history.isSd() ? "sd" : "internal") : "none";
    sendJson(req, 200, d);
}

void handleLocalePost(AsyncWebServerRequest* req, uint8_t* data, size_t len, size_t index, size_t total) {
    if (index == 0 && !SpoolhardAuth::requireAuth(req)) return;
    if (!accumulate(req, data, len, index, total)) return;
    JsonDocument body;
    if (deserializeJson(body, (const char*)req->_tempObject, total)) {
        sendErr(req, 400, "invalid JSON");
        return;
    }
    if (!LocaleConfig::save(body["tz"] | "", body["tz_name"] | "", body["currency"] | "")) {
        sendErr(req, 400, "invalid time zone or currency");
        return;
    }
    handleLocaleGet(req);
}

}  // namespace

void registerHistoryRoutes(AsyncWebServer& server) {
    server.on(AsyncURIMatcher::exact("/api/locale"), HTTP_GET, handleLocaleGet);
    server.on(AsyncURIMatcher::exact("/api/locale"), HTTP_POST,
              [](AsyncWebServerRequest*) {}, nullptr, handleLocalePost);
    // Literal sub-routes before the per-id routes ("summary" would match <id>).
    server.on(AsyncURIMatcher::exact("/api/history/summary"), HTTP_GET, handleSummary);
    server.on(AsyncURIMatcher::exact("/api/history/prune"), HTTP_POST,
              [](AsyncWebServerRequest*) {}, nullptr, handlePrune);
    spoolhard::addPathRoute(server, HTTP_GET, "/api/history/", "/preview", false, false, handlePreview);
    spoolhard::addPathRoute(server, HTTP_GET, "/api/history/", "", false, false, handleGet);
    spoolhard::addPathRoute(server, HTTP_POST, "/api/history/", "", false, false,
                            [](AsyncWebServerRequest*) {}, handleEdit);
    spoolhard::addPathRoute(server, HTTP_DELETE, "/api/history/", "", false, false, handleDelete);
    spoolhard::addPathReject(server, HTTP_ALL, "/api/history/");
    server.on(AsyncURIMatcher::exact("/api/history"), HTTP_GET, handleList);
}
