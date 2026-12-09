/* Stand-in for Wine's wine/debug.h, enough for dlls/amdxc64/main.c built outside Wine: its trace lines go to stderr when
 * AMDXC_TRACE is set. LGPL 2.1, as the code it serves. */
#pragma once
#include <stdio.h>
#include <stdlib.h>

#define WINE_DEFAULT_DEBUG_CHANNEL(ch) static const char wine_dbch[] = #ch
#define WINE_DPRINTF_(level, ...) do { if (getenv("AMDXC_TRACE")) { fprintf(stderr, "%s:%s:%s ", level, wine_dbch, __func__); \
	fprintf(stderr, __VA_ARGS__); } } while (0)
#define TRACE(...) WINE_DPRINTF_("trace", __VA_ARGS__)
#define WARN(...) WINE_DPRINTF_("warn", __VA_ARGS__)
#define FIXME(...) WINE_DPRINTF_("fixme", __VA_ARGS__)
#define ERR(...) WINE_DPRINTF_("err", __VA_ARGS__)

/* One of a few rotating buffers, so several may appear in one line. */
static inline const char *debugstr_guid(const GUID *g) {
	static char buf[4][40];
	static int n;
	char *b = buf[n++ & 3];
	if (!g) return "(null)";
	snprintf(b, sizeof buf[0], "{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", (unsigned long)g->Data1, g->Data2, g->Data3,
	         g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3], g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
	return b;
}
