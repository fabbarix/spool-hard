#pragma once
#include <Arduino.h>
#include <FS.h>
#include <ArduinoJson.h>
#include <functional>
#include <map>
#include <vector>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

// Print history — one record per print job.
//
// Storage: `<dir>/jobs.jsonl` (JSON Lines, same append + "x " tombstone
// scheme as SpoolStore) plus `<dir>/<id>.png` / `<id>_s.png` plate previews
// pulled out of the job's 3MF. `<dir>` is /spoolease/history on the SD card,
// or /history on internal LittleFS when no card is mounted at boot.
//
// Writers: BambuPrinter (loopTask) opens a record at print start, attaches
// the analysis (tools, slicer estimates, preview) and closes it at the end;
// the web API edits / deletes. All public calls take the recursive store
// mutex, then SdLock for the file I/O (lock order: store mutex -> SdLock).

struct JobTool {
    int     tool     = -1;     // slicer tool index (T<n>)
    String  spool;             // spool id billed ("" = unmapped tray)
    String  material;
    String  color;             // RRGGBB[AA]
    int     ams_unit = -1;     // 0..3, 254 = external holder
    int     slot     = -1;
    float   grams    = 0.f;    // billed grams (net extrusion up to the end %)
    float   slicer_g = -1.f;   // slicer's used_g for this filament (-1 unknown)
    float   rate     = -1.f;   // cost per gram snapshot at billing (-1 unknown)
    float   cost     = -1.f;   // grams * rate, or user override (-1 unknown)
};

struct JobRecord {
    String   id;                    // "j" + 8 hex (start epoch) + 4 hex (random)
    String   printer;               // printer serial
    String   printer_name;
    String   name;                  // subtask_name
    int      plate      = -1;
    String   task_id;
    String   job_key;               // BambuPrinter::_jobKey() at start
    uint32_t started_at = 0;        // UTC epoch s (0 = clock not set yet)
    uint32_t ended_at   = 0;
    String   status;                // running | finished | failed | cancelled | interrupted
    int      progress   = 0;        // last progress % seen
    int32_t  est_s      = -1;       // slicer time estimate
    float    est_g      = -1.f;     // slicer weight estimate
    std::vector<JobTool> tools;
    float    grams      = 0.f;
    float    cost       = -1.f;     // sum of known tool costs, -1 if none known
    bool     cost_partial = false;  // some tools had no price
    String   currency;
    bool     preview    = false;
    bool     preview_small = false;
    String   note;
    bool     edited     = false;
    String   orig_json;             // pre-edit {grams,cost,tools} (first edit only)

    void toJson(JsonObject o) const;
    bool fromJson(JsonObjectConst o);
    // Sum tools into grams / cost / cost_partial.
    void recomputeTotals();
};

class JobHistory {
public:
    JobHistory();
    // `dir` must exist or be creatable on `fs`.
    void begin(fs::FS& fs, const String& dir, bool isSd);
    bool ready() const { return _fs != nullptr; }
    bool isSd() const { return _isSd; }
    const String& dir() const { return _dir; }

    // Insert or replace by id (assigns an id when empty). Returns false on
    // I/O failure.
    bool upsert(JobRecord& rec);
    bool get(const String& id, JobRecord& out);
    // Removes the record and its preview files.
    bool remove(const String& id);
    // Newest first (by started_at, then id).
    std::vector<JobRecord> list(size_t offset, size_t limit);
    size_t count();
    // Sequential pass over every live record (summary / export).
    void forEach(const std::function<void(const JobRecord&)>& fn);
    // Most recent "running" record of `printer` (any job key), if any.
    bool findRunning(const String& printer, JobRecord& out);

    String previewPath(const String& id, bool small) const;
    bool   savePreview(const String& id, bool small, const uint8_t* data, size_t len);
    bool   hasPreviewFile(const String& id, bool small);

    uint32_t generation() const { return _gen; }

    static String newId(uint32_t epoch);

private:
    struct Idx { size_t off; uint32_t started; };
    bool _readAt(size_t off, JobRecord& out);
    bool _append(const JobRecord& rec, size_t& off);
    bool _tombstone(size_t off);
    void _rebuild();
    bool _pack();

    fs::FS*  _fs = nullptr;
    String   _dir, _path;
    bool     _isSd = false;
    std::map<String, Idx> _idx;
    size_t   _dead = 0;
    uint32_t _gen  = 0;
    SemaphoreHandle_t _mtx;
};

extern JobHistory g_history;
