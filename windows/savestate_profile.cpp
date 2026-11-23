/**
 * @file	savestate_profile.cpp
 * @brief	Per-game save-state profiles and frontend IPC (Windows build)
 *
 * Design notes
 * ------------
 * - NP2kai's statsave engine already serialises the whole machine.  This
 *   module only decides *where* the slots live and *when* the deferred
 *   statsave_save_d()/statsave_load_d() calls run.
 * - The frontend starts the emulator with:
 *       /ssprofile:<game-id> /ssroot:<state-root> /ssipc:<ipc-dir>
 *   game-id is the same md5(relpath)[:10] used by the launcher, so every
 *   game gets its own directory with ten slots:
 *       <root>\<game-id>\slot00.nst ... slot09.nst
 * - IPC is intentionally file based (no sockets, no named pipes):
 *       request : <ipc>\req-<id>.json
 *       response: <ipc>\res-<id>.json
 *       status  : <ipc>\status.json   (heartbeat, every second)
 *   Both sides use write-to-temp + rename, so a reader never observes a
 *   partially written JSON document.
 * - Operations run on the emulation thread inside the frame loop.  The
 *   public statsave_save()/statsave_load() only queue the work (through
 *   g_u8ControlState); the matching _d() function performs it at a safe
 *   frame boundary.
 */

#include "compiler.h"
#include "statsave.h"
#include "savestate_profile.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <time.h>

extern int __argc;
extern char **__argv;

#define SS_PROFILE_MAX		64
#define SS_SLOT_COUNT		10
#define SS_JSON_MAX			65536
#define SS_POLL_INTERVAL	80		// ms
#define SS_STATUS_INTERVAL	1000	// ms
#define SS_FILETIME_1970	116444736000000000ULL

static bool		g_initialized;
static bool		g_enabled;
static bool		g_hasIpc;
static TCHAR	g_root[MAX_PATH];
static TCHAR	g_ipc[MAX_PATH];
static TCHAR	g_profile[SS_PROFILE_MAX];
static char		g_profileA[SS_PROFILE_MAX];
static DWORD	g_lastPoll;
static DWORD	g_lastStatus;
static bool		g_pending;
static int		g_pendingId;
static char		g_pendingOp[16];
static int		g_pendingSlot;

// ---- small helpers -------------------------------------------------------

static void ss_t2a(const TCHAR *src, char *dst, int cap) {
	if (!dst || cap <= 0) {
		return;
	}
	dst[0] = 0;
	if (!src) {
		return;
	}
#if defined(_UNICODE)
	WideCharToMultiByte(CP_ACP, 0, src, -1, dst, cap, NULL, NULL);
	dst[cap - 1] = 0;
#else
	lstrcpynA(dst, src, cap);
#endif
}

static void ss_a2t(const char *src, TCHAR *dst, int cap) {
	if (!dst || cap <= 0) {
		return;
	}
	dst[0] = 0;
	if (!src) {
		return;
	}
#if defined(_UNICODE)
	MultiByteToWideChar(CP_ACP, 0, src, -1, dst, cap);
	dst[cap - 1] = 0;
#else
	lstrcpynA(dst, src, cap);
#endif
}

static void ss_copy(TCHAR *dst, int cap, const TCHAR *src) {
	if (!dst || cap <= 0) {
		return;
	}
	lstrcpyn(dst, src ? src : TEXT(""), cap);
	dst[cap - 1] = 0;
}

static void ss_join(TCHAR *out, int cap, const TCHAR *dir, const TCHAR *name) {
	int len;

	if (!out || cap <= 0) {
		return;
	}
	ss_copy(out, cap, dir);
	len = lstrlen(out);
	if (len > 0 && out[len - 1] != TEXT('\\') && out[len - 1] != TEXT('/')) {
		if (len < cap - 1) {
			out[len++] = TEXT('\\');
			out[len] = 0;
		}
	}
	if (len < cap - 1) {
		ss_copy(out + len, cap - len, name);
	}
}

static void ss_exe_dir(TCHAR *out, int cap) {
	TCHAR path[MAX_PATH];
	TCHAR *slash;

	path[0] = 0;
	GetModuleFileName(NULL, path, NELEMENTS(path));
	path[NELEMENTS(path) - 1] = 0;
	slash = _tcsrchr(path, TEXT('\\'));
	if (slash) {
		*slash = 0;
	}
	ss_copy(out, cap, path);
}

static void ss_ensure_dir(const TCHAR *path) {
	TCHAR tmp[MAX_PATH];
	int len;
	int i;

	ss_copy(tmp, NELEMENTS(tmp), path);
	len = lstrlen(tmp);
	for (i = 0; i < len; i++) {
		if ((tmp[i] == TEXT('\\') || tmp[i] == TEXT('/')) && i > 2) {
			TCHAR saved = tmp[i];
			tmp[i] = 0;
			CreateDirectory(tmp, NULL);
			tmp[i] = saved;
		}
	}
	CreateDirectory(tmp, NULL);
}

static bool ss_valid_profile(const char *id) {
	int len;
	int i;

	if (!id) {
		return false;
	}
	len = (int)strlen(id);
	if (len < 1 || len >= SS_PROFILE_MAX || strstr(id, "..") != NULL) {
		return false;
	}
	for (i = 0; i < len; i++) {
		const unsigned char c = (unsigned char)id[i];
		if (!isalnum(c) && c != '_' && c != '-' && c != '.') {
			return false;
		}
	}
	return true;
}

static void ss_profile_dir(TCHAR *out, int cap) {
	ss_join(out, cap, g_root, g_profile);
}

static void ss_slot_path(int slot, TCHAR *out, int cap) {
	TCHAR dir[MAX_PATH];
	TCHAR name[32];

	ss_profile_dir(dir, NELEMENTS(dir));
	_sntprintf(name, NELEMENTS(name), TEXT("slot%02d.nst"), slot);
	name[NELEMENTS(name) - 1] = 0;
	ss_join(out, cap, dir, name);
}

static unsigned __int64 ss_file_epoch(const TCHAR *path, unsigned __int64 *size) {
	WIN32_FILE_ATTRIBUTE_DATA fad;
	ULARGE_INTEGER ft;

	if (size) {
		*size = 0;
	}
	if (!GetFileAttributesEx(path, GetFileExInfoStandard, &fad)) {
		return 0;
	}
	if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
		return 0;
	}
	if (size) {
		*size = ((unsigned __int64)fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
	}
	ft.LowPart = fad.ftLastWriteTime.dwLowDateTime;
	ft.HighPart = fad.ftLastWriteTime.dwHighDateTime;
	if (ft.QuadPart < SS_FILETIME_1970) {
		return 0;
	}
	return (ft.QuadPart - SS_FILETIME_1970) / 10000000ULL;
}

static bool ss_read_file(const TCHAR *path, char *buf, int cap) {
	FILE *fp;
	size_t got;

	if (!buf || cap <= 1) {
		return false;
	}
	buf[0] = 0;
	fp = _tfopen(path, TEXT("rb"));
	if (!fp) {
		return false;
	}
	got = fread(buf, 1, (size_t)(cap - 1), fp);
	fclose(fp);
	buf[got] = 0;
	return got > 0;
}

static bool ss_write_file_atomic(const TCHAR *path, const char *data, int len) {
	TCHAR tmp[MAX_PATH];
	FILE *fp;
	bool ok;
	int tries;

	if (!path || !data || len < 0) {
		return false;
	}
	ss_copy(tmp, NELEMENTS(tmp), path);
	if (lstrlen(tmp) + 5 >= NELEMENTS(tmp)) {
		return false;
	}
	lstrcat(tmp, TEXT(".tmp"));
	fp = _tfopen(tmp, TEXT("wb"));
	if (!fp) {
		return false;
	}
	if (len > 0) {
		fwrite(data, 1, (size_t)len, fp);
	}
	fflush(fp);
	fclose(fp);
	ok = false;
	for (tries = 0; tries < 5; tries++) {
		if (MoveFileEx(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
			ok = true;
			break;
		}
		Sleep(10);
	}
	if (!ok) {
		DeleteFile(tmp);
	}
	return ok;
}

static void ss_append(char *out, int cap, const char *fmt, ...) {
	int len;
	va_list ap;

	if (!out || cap <= 1) {
		return;
	}
	len = (int)strlen(out);
	if (len >= cap - 1) {
		return;
	}
	va_start(ap, fmt);
	_vsnprintf(out + len, (size_t)(cap - len - 1), fmt, ap);
	va_end(ap);
	out[cap - 1] = 0;
}

/**
 * Return the value that follows "<key>": in a flat JSON object.
 *
 * A plain strstr() is not sufficient here: {"op":"profile"} already contains
 * the *value* "profile".  A candidate only counts as a key when it is
 * preceded by '{', ',' or whitespace and followed by optional whitespace and
 * a colon, so string values are never mistaken for keys.
 */
static const char *ss_json_value(const char *json, const char *key) {
	char pattern[64];
	const char *p;
	int klen;
	int plen;

	if (!json || !key) {
		return NULL;
	}
	klen = (int)strlen(key);
	if (klen <= 0 || klen >= (int)sizeof(pattern) - 2) {
		return NULL;
	}
	pattern[0] = '"';
	memcpy(pattern + 1, key, (size_t)klen);
	pattern[klen + 1] = '"';
	pattern[klen + 2] = 0;
	plen = klen + 2;

	p = json;
	while ((p = strstr(p, pattern)) != NULL) {
		const char *q = p + plen;

		if (p > json) {
			const char before = p[-1];
			if (before != '{' && before != ',' &&
				before != ' ' && before != '\t' &&
				before != '\r' && before != '\n') {
				p = q;
				continue;
			}
		}
		while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
			q++;
		}
		if (*q != ':') {
			p = q;
			continue;
		}
		q++;
		while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') {
			q++;
		}
		return q;
	}
	return NULL;
}

static bool ss_json_string(const char *json, const char *key, char *out, int cap) {
	const char *p;
	int n;

	if (!out || cap <= 0) {
		return false;
	}
	out[0] = 0;
	p = ss_json_value(json, key);
	if (!p || *p != '"') {
		return false;
	}
	p++;
	n = 0;
	while (*p && *p != '"' && n < cap - 1) {
		if (*p == '\\' && p[1]) {
			p++;
			switch (*p) {
			case 'n': out[n++] = '\n'; break;
			case 'r': out[n++] = '\r'; break;
			case 't': out[n++] = '\t'; break;
			default:  out[n++] = *p;    break;
			}
			p++;
		} else {
			out[n++] = *p++;
		}
	}
	out[n] = 0;
	return n > 0;
}

static int ss_json_int(const char *json, const char *key, int fallback) {
	const char *p = ss_json_value(json, key);

	if (!p) {
		return fallback;
	}
	if (!isdigit((unsigned char)*p) && *p != '-') {
		return fallback;
	}
	return (int)strtol(p, NULL, 10);
}

// ---- JSON documents ------------------------------------------------------

static void ss_slots_json(char *out, int cap) {
	int i;

	ss_append(out, cap, "[");
	for (i = 0; i < SS_SLOT_COUNT; i++) {
		TCHAR path[MAX_PATH];
		unsigned __int64 size = 0;
		unsigned __int64 stamp;

		ss_slot_path(i, path, NELEMENTS(path));
		stamp = ss_file_epoch(path, &size);
		if (i) {
			ss_append(out, cap, ",");
		}
		ss_append(out, cap,
			"{\"slot\":%d,\"occupied\":%s,\"bytes\":%I64u,\"modified\":%I64u}",
			i, stamp ? "true" : "false", size, stamp);
	}
	ss_append(out, cap, "]");
}

/** Append a TCHAR path as a JSON string body (backslashes escaped). */
static void ss_json_escape(TCHAR *src, char *out, int cap) {
	char a[MAX_PATH];
	int i;
	int n = 0;

	if (!out || cap <= 1) {
		return;
	}
	ss_t2a(src, a, NELEMENTS(a));
	for (i = 0; a[i] && n < cap - 2; i++) {
		const unsigned char c = (unsigned char)a[i];
		if (c == '\\' || c == '"') {
			out[n++] = '\\';
			out[n++] = (char)c;
		} else if (c < 0x20) {
			out[n++] = ' ';
		} else {
			out[n++] = (char)c;
		}
	}
	out[n] = 0;
}

static void ss_write_status_ex(bool running) {
	char buf[8192];
	char root[MAX_PATH * 2];
	TCHAR path[MAX_PATH];

	if (!g_hasIpc) {
		return;
	}
	ss_json_escape(g_root, root, NELEMENTS(root));
	buf[0] = 0;
	ss_append(buf, sizeof(buf),
		"{\"ok\":true,\"running\":%s,\"protocol\":1,\"pid\":%lu,"
		"\"profile\":\"%s\",\"root\":\"%s\",\"slots\":",
		running ? "true" : "false",
		(unsigned long)GetCurrentProcessId(), g_profileA, root);
	ss_slots_json(buf, sizeof(buf));
	ss_append(buf, sizeof(buf), ",\"updated\":%I64u}",
		(unsigned __int64)time(NULL));
	ss_join(path, NELEMENTS(path), g_ipc, TEXT("status.json"));
	ss_write_file_atomic(path, buf, (int)strlen(buf));
}

static void ss_write_status(void) {
	ss_write_status_ex(true);
}

static void ss_write_response(int id, const char *op, int slot, bool ok,
							  int code, const char *error) {
	char buf[8192];
	char name[64];
	TCHAR path[MAX_PATH];

	if (!g_hasIpc || id < 0) {
		return;
	}
	buf[0] = 0;
	ss_append(buf, sizeof(buf),
		"{\"ok\":%s,\"id\":%d,\"op\":\"%s\",\"profile\":\"%s\","
		"\"slot\":%d,\"code\":%d",
		ok ? "true" : "false", id, op ? op : "", g_profileA, slot, code);
	if (error && error[0]) {
		ss_append(buf, sizeof(buf), ",\"error\":\"%s\"", error);
	}
	ss_append(buf, sizeof(buf), ",\"slots\":");
	ss_slots_json(buf, sizeof(buf));
	ss_append(buf, sizeof(buf), ",\"updated\":%I64u}",
		(unsigned __int64)time(NULL));

	_snprintf(name, NELEMENTS(name), "res-%d.json", id);
	name[NELEMENTS(name) - 1] = 0;
	ss_join(path, NELEMENTS(path), g_ipc, name);
	ss_write_file_atomic(path, buf, (int)strlen(buf));
}

// ---- profile switching ---------------------------------------------------

static bool ss_apply_profile(const char *id) {
	TCHAR dir[MAX_PATH];

	if (!ss_valid_profile(id)) {
		return false;
	}
	if (strcmp(g_profileA, id) == 0) {
		return true;
	}
	lstrcpynA(g_profileA, id, NELEMENTS(g_profileA));
	ss_a2t(id, g_profile, NELEMENTS(g_profile));
	ss_profile_dir(dir, NELEMENTS(dir));
	ss_ensure_dir(dir);
	ss_write_status();
	return true;
}

// ---- deferred statsave completion ---------------------------------------

static void ss_process_deferred(void) {
	UINT8 request = g_u8ControlState;
	int ret = 0;

	if (!request) {
		return;
	}
	g_u8ControlState = 0;
	if (request == 1) {
		ret = statsave_save_d();
	} else if (request == 2) {
		ret = statsave_load_d();
	} else {
		return;
	}
	if (g_pending) {
		const bool ok = (ret != STATFLAG_FAILURE);
		g_pending = false;
		ss_write_status();
		ss_write_response(g_pendingId, g_pendingOp, g_pendingSlot, ok, ret,
			ok ? NULL : "statsave reported a failure");
		g_pendingId = -1;
		g_pendingSlot = -1;
		g_pendingOp[0] = 0;
	}
}

// ---- IPC polling ---------------------------------------------------------

static void ss_remove_stale_requests(void) {
	TCHAR pattern[MAX_PATH];
	WIN32_FIND_DATA fd;
	HANDLE h;

	ss_join(pattern, NELEMENTS(pattern), g_ipc, TEXT("req-*.json"));
	h = FindFirstFile(pattern, &fd);
	if (h == INVALID_HANDLE_VALUE) {
		return;
	}
	do {
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
			TCHAR path[MAX_PATH];
			ss_join(path, NELEMENTS(path), g_ipc, fd.cFileName);
			DeleteFile(path);
		}
	} while (FindNextFile(h, &fd));
	FindClose(h);
}

static void ss_handle_request(const char *json, int id) {
	char op[24];
	char profile[SS_PROFILE_MAX];
	int slot;
	bool ok = false;
	const char *error = NULL;

	if (!ss_json_string(json, "op", op, NELEMENTS(op))) {
		ss_write_response(id, "?", -1, false, -1, "missing op");
		return;
	}
	slot = ss_json_int(json, "slot", -1);

	if (!strcmp(op, "ping") || !strcmp(op, "list")) {
		ss_write_response(id, op, -1, true, 0, NULL);
		return;
	}

	if (!strcmp(op, "profile")) {
		if (ss_json_string(json, "profile", profile, NELEMENTS(profile)) &&
			ss_apply_profile(profile)) {
			ss_write_status();
			ss_write_response(id, op, -1, true, 0, NULL);
		} else {
			ss_write_response(id, op, -1, false, -1, "invalid profile id");
		}
		return;
	}

	if (!strcmp(op, "delete")) {
		TCHAR path[MAX_PATH];

		if (slot < 0 || slot >= SS_SLOT_COUNT) {
			ss_write_response(id, op, slot, false, -1, "slot out of range");
			return;
		}
		ss_slot_path(slot, path, NELEMENTS(path));
		ok = (DeleteFile(path) != 0) ||
			 (GetLastError() == ERROR_FILE_NOT_FOUND);
		ss_write_status();
		ss_write_response(id, op, slot, ok, 0, ok ? NULL : "could not delete slot");
		return;
	}

	if (!strcmp(op, "save") || !strcmp(op, "load")) {
		TCHAR path[MAX_PATH];
		unsigned __int64 size = 0;

		if (slot < 0 || slot >= SS_SLOT_COUNT) {
			ss_write_response(id, op, slot, false, -1, "slot out of range");
			return;
		}
		if (g_pending) {
			ss_write_response(id, op, slot, false, -2,
				"another state operation is in progress");
			return;
		}
		ss_slot_path(slot, path, NELEMENTS(path));
		if (!strcmp(op, "load")) {
			if (ss_file_epoch(path, &size) == 0) {
				ss_write_response(id, op, slot, false, -1, "slot is empty");
				return;
			}
		}
		g_pending = true;
		g_pendingId = id;
		g_pendingSlot = slot;
		lstrcpynA(g_pendingOp, op, NELEMENTS(g_pendingOp));
		if (!strcmp(op, "save")) {
			statsave_save(path);
		} else {
			statsave_load(path);
		}
		return;
	}

	error = "unknown op";
	ss_write_response(id, op, slot, false, -1, error);
}

static void ss_poll_ipc(void) {
	TCHAR pattern[MAX_PATH];
	TCHAR path[MAX_PATH];
	WIN32_FIND_DATA fd;
	HANDLE h;
	char buf[SS_JSON_MAX];
	char nameA[MAX_PATH];
	int id;

	ss_join(pattern, NELEMENTS(pattern), g_ipc, TEXT("req-*.json"));
	h = FindFirstFile(pattern, &fd);
	if (h == INVALID_HANDLE_VALUE) {
		return;
	}
	ss_join(path, NELEMENTS(path), g_ipc, fd.cFileName);
	ss_t2a(fd.cFileName, nameA, NELEMENTS(nameA));
	FindClose(h);

	// File name is req-<id>.json; the payload also carries the same id.
	id = -1;
	{
		const char *dash = strrchr(nameA, '-');
		if (dash) {
			id = (int)strtol(dash + 1, NULL, 10);
		}
	}
	if (!ss_read_file(path, buf, sizeof(buf))) {
		DeleteFile(path);
		return;
	}
	if (id < 0) {
		id = ss_json_int(buf, "id", -1);
	}
	DeleteFile(path);
	ss_handle_request(buf, id);
}

// ---- public API ----------------------------------------------------------

void savestate_profile_initialize(void) {
	const char *profile = NULL;
	const char *root = NULL;
	const char *ipc = NULL;
	TCHAR dir[MAX_PATH];
	int i;

	if (g_initialized) {
		return;
	}
	g_initialized = true;
	g_enabled = false;
	g_hasIpc = false;

	for (i = 1; i < __argc; i++) {
		const char *arg = __argv[i];
		const char *value;

		if (!arg) {
			continue;
		}
		if (arg[0] != '/' && arg[0] != '-') {
			continue;
		}
		value = arg + 1;
		if (_strnicmp(value, "ssprofile:", 10) == 0) {
			profile = value + 10;
		} else if (_strnicmp(value, "ssroot:", 7) == 0) {
			root = value + 7;
		} else if (_strnicmp(value, "ssipc:", 6) == 0) {
			ipc = value + 6;
		}
	}

	if (!ss_valid_profile(profile)) {
		OutputDebugStringA("NP2kai: save-state profiles not requested\n");
		return;
	}

	if (root && root[0]) {
		ss_a2t(root, g_root, NELEMENTS(g_root));
	} else {
		ss_exe_dir(g_root, NELEMENTS(g_root));
	}
	ss_ensure_dir(g_root);

	lstrcpynA(g_profileA, profile, NELEMENTS(g_profileA));
	ss_a2t(profile, g_profile, NELEMENTS(g_profile));
	ss_profile_dir(dir, NELEMENTS(dir));
	ss_ensure_dir(dir);

	g_enabled = true;

	if (ipc && ipc[0]) {
		ss_a2t(ipc, g_ipc, NELEMENTS(g_ipc));
		ss_ensure_dir(g_ipc);
		g_hasIpc = true;
		ss_remove_stale_requests();
		g_lastPoll = GetTickCount() - SS_POLL_INTERVAL;
		g_lastStatus = GetTickCount() - SS_STATUS_INTERVAL;
		ss_write_status();
	}

	OutputDebugStringA("NP2kai: per-game save-state profiles enabled\n");
}

void savestate_profile_process(void) {
	DWORD now;

	if (!g_enabled) {
		return;
	}
	ss_process_deferred();
	if (!g_hasIpc) {
		return;
	}
	now = GetTickCount();
	if ((now - g_lastStatus) >= SS_STATUS_INTERVAL || now < g_lastStatus) {
		ss_write_status();
		g_lastStatus = now;
	}
	if (now >= g_lastPoll && (now - g_lastPoll) < SS_POLL_INTERVAL) {
		return;
	}
	g_lastPoll = now;
	ss_poll_ipc();
}

void savestate_profile_terminate(void) {
	if (g_enabled && g_hasIpc) {
		// Final heartbeat with running:false.  Readers still validate the PID,
		// so a stale file is never mistaken for a live emulator either way.
		ss_write_status_ex(false);
	}
}

BOOL savestate_profile_enabled(void) {
	return g_enabled ? TRUE : FALSE;
}

BOOL savestate_profile_stat_path(OEMCHAR *path, const OEMCHAR *ext, int size) {
	int slot = -1;

	if (!g_enabled || !path || !ext || size <= 0) {
		return FALSE;
	}
	if ((ext[0] == TEXT('S') || ext[0] == TEXT('s')) &&
		isdigit((unsigned char)ext[1]) &&
		isdigit((unsigned char)ext[2]) && ext[3] == 0) {
		slot = (ext[1] - TEXT('0')) * 10 + (ext[2] - TEXT('0'));
	} else if (isdigit((unsigned char)ext[0]) &&
			   isdigit((unsigned char)ext[1]) && ext[2] == 0) {
		slot = (ext[0] - TEXT('0')) * 10 + (ext[1] - TEXT('0'));
	}
	if (slot < 0 || slot >= SS_SLOT_COUNT) {
		return FALSE;
	}
	ss_slot_path(slot, path, size);
	return TRUE;
}
