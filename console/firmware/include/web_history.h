#pragma once
#include <ESPAsyncWebServer.h>

// /api/history* and /api/locale (see web_history.cpp). Call from
// ConsoleWebServer::_setupRoutes before any broader /api/ route.
void registerHistoryRoutes(AsyncWebServer& server);
