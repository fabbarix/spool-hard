#pragma once
#include <Arduino.h>

// Wall clock + money settings (NVS namespace "locale").
//
//   tz       POSIX TZ rule, e.g. "CET-1CEST,M3.5.0,M10.5.0/3". Default "UTC0".
//            The web UI derives it from the browser's IANA zone on first
//            visit (decision 6A) and can change it; the LCD uses it to show
//            local times. Records always store UTC epoch seconds.
//   tz_name  IANA name the rule came from ("Europe/Rome"), display only.
//   currency ISO 4217 code shown next to costs, default "EUR".
//
// SNTP (pool.ntp.org, time.cloudflare.com) is started by begin() through
// configTzTime so the TZ rule survives the sync (configTime would reset it).
namespace LocaleConfig {

void   begin();                    // load NVS, apply TZ, start SNTP
String tz();
String tzName();
String currency();
// Empty arguments keep the current value. Returns false on a bad value.
bool   save(const String& tz, const String& tzName, const String& currency);

// True once SNTP has produced a plausible time (after 2024-01-01).
bool     clockSet();
// UTC epoch seconds, or 0 while the clock is not set.
uint32_t nowEpoch();
// Epoch of the last successful SNTP sync (0 = never this boot).
uint32_t lastSync();
// "HH:MM" local time for `epoch` (or now when 0); "--:--" while unset.
String   hhmm(uint32_t epoch = 0);

}  // namespace LocaleConfig
