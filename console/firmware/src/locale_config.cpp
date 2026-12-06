#include "locale_config.h"
#include <Preferences.h>
#include <time.h>
#include <esp_sntp.h>
#include "spoolhard/ring_log.h"
#include "spoolhard/serial_mirror.h"

namespace {
constexpr const char* NS = "locale";
constexpr uint32_t kPlausibleEpoch = 1704067200;   // 2024-01-01
String s_tz = "UTC0", s_tzName = "UTC", s_cur = "EUR";
volatile uint32_t s_lastSync = 0;

void onSync(struct timeval* tv) {
    s_lastSync = tv ? (uint32_t)tv->tv_sec : (uint32_t)time(nullptr);
}

void applyTz() {
    setenv("TZ", s_tz.c_str(), 1);
    tzset();
}

// A POSIX TZ rule is printable ASCII starting with a 3+ letter (or <...>)
// zone name; reject anything else rather than handing garbage to tzset().
bool validTz(const String& tz) {
    if (tz.length() < 3 || tz.length() > 63) return false;
    for (size_t i = 0; i < tz.length(); ++i) {
        char c = tz[i];
        if (c < 0x20 || c > 0x7e) return false;
    }
    return isalpha((unsigned char)tz[0]) || tz[0] == '<';
}

bool validCurrency(const String& c) {
    if (c.length() < 1 || c.length() > 8) return false;
    for (size_t i = 0; i < c.length(); ++i) {
        if (c[i] < 0x21 || c[i] > 0x7e) return false;
    }
    return true;
}
}  // namespace

namespace LocaleConfig {

void begin() {
    Preferences p;
    if (p.begin(NS, true)) {
        String tz = p.getString("tz", "");
        String nm = p.getString("tz_name", "");
        String cu = p.getString("cur", "");
        p.end();
        if (validTz(tz)) s_tz = tz;
        if (nm.length()) s_tzName = nm;
        if (validCurrency(cu)) s_cur = cu;
    }
    sntp_set_time_sync_notification_cb(onSync);
    // configTzTime sets TZ after starting SNTP, unlike configTime(0,0,..)
    // which would pin the zone to UTC.
    configTzTime(s_tz.c_str(), "pool.ntp.org", "time.cloudflare.com");
    applyTz();
    Serial.printf("[Locale] tz=%s (%s) currency=%s\n",
                  s_tz.c_str(), s_tzName.c_str(), s_cur.c_str());
}

String tz()       { return s_tz; }
String tzName()   { return s_tzName; }
String currency() { return s_cur; }

bool save(const String& tz, const String& tzName, const String& currency) {
    if (tz.length() && !validTz(tz)) return false;
    if (currency.length() && !validCurrency(currency)) return false;
    Preferences p;
    if (!p.begin(NS, false)) return false;
    if (tz.length()) {
        s_tz = tz;
        p.putString("tz", tz);
        s_tzName = tzName.length() ? tzName : tz;
        p.putString("tz_name", s_tzName);
        applyTz();
    }
    if (currency.length()) {
        s_cur = currency;
        p.putString("cur", currency);
    }
    p.end();
    dlog("locale", "saved tz=%s (%s) currency=%s",
         s_tz.c_str(), s_tzName.c_str(), s_cur.c_str());
    return true;
}

bool clockSet() { return (uint32_t)time(nullptr) >= kPlausibleEpoch; }

uint32_t nowEpoch() {
    uint32_t t = (uint32_t)time(nullptr);
    return t >= kPlausibleEpoch ? t : 0;
}

uint32_t lastSync() { return s_lastSync; }

String hhmm(uint32_t epoch) {
    if (!epoch) epoch = nowEpoch();
    if (!epoch) return "--:--";
    time_t t = (time_t)epoch;
    struct tm lt;
    localtime_r(&t, &lt);
    char buf[8];
    snprintf(buf, sizeof(buf), "%02d:%02d", lt.tm_hour, lt.tm_min);
    return String(buf);
}

}  // namespace LocaleConfig
