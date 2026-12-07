// External-tool bridge (see bridge.h): BizHawk's mcp-bizhawk protocol over
// TCP, so Claude Code (or any MCP client) can inspect and change the game.
#include "bridge.h"
#include "config.h"
#include "game.h"
#include "json.h"
#include "machine.h"
#include "mem.h"
#include "osd.h"
#include "png.h"
#include "rec.h"
#include "state.h"
#include <SDL2/SDL.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <direct.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define close_sock closesocket
#define make_dir(p) _mkdir(p)
static bool would_block(void) { int e = WSAGetLastError(); return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS; }
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define close_sock close
#define make_dir(p) mkdir(p, 0755)
static bool would_block(void) { return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS; }
#endif

const char *opt_socket_ip;
int opt_socket_port;

#define RETRY_MS     2000           // between connection attempts
#define MAX_LINE     (16 << 20)     // a longer line is a broken peer
#define RANGE_MAX    4096           // read_range / write_range, as in bridge.lua
#define SEARCH_MAX   5000           // most offsets a search returns

static bridge_hooks_t hk;
static bool enabled;
static char host[256];
static int port;
static sock_t sock = BAD_SOCK;
static bool connecting, connected, awaiting;   // awaiting: a reply to our last line is due
static uint32_t next_try;
static sbuf_t rx, tx;                          // received bytes not yet a whole line; unsent bytes
static sbuf_t pending;                         // RESULT to send with the next line
static bool have_pending;
static uint32_t oneshot[2];                    // press_buttons: held for the next frame only

/* ---------------------------------------------------------------- */
/* Memory domains                                                   */
/* ---------------------------------------------------------------- */

// Offsets are per domain, as in BizHawk. RAM2 holds the game's code and
// variables (the profile's RAM locations are RAM2 offsets), so it's the
// default. "System Bus" takes physical addresses, or KSEG0/KSEG1 ones
// (0x8.../0xa...) as the game's code uses them.
typedef struct { const char *name; uint32_t size, phys; bool writable; } domain_t;
static const domain_t domains[] = {
    { "RAM2", RAM2_SIZE, 0x08000000u, true },
    { "RAM0", RAM0_SIZE, 0x00000000u, true },
    { "ROM", ROM_SIZE, 0x1fc00000u, false },
    { "System Bus", 0x20000000u, 0, true },
};
#define NDOMAINS (int)(sizeof domains / sizeof domains[0])
#define BUS (&domains[NDOMAINS - 1])

static const domain_t *find_domain(const json_t *p, char *err, size_t n)
{
    const json_t *d = json_get(p, "domain");
    if (!d) return &domains[0];
    if (d->type == JSON_STR)
        for (int i = 0; i < NDOMAINS; i++)
            if (!SDL_strcasecmp(d->str, domains[i].name)) return &domains[i];
    snprintf(err, n, "unknown memory domain: %s (use RAM2, RAM0, ROM or System Bus)", d->type == JSON_STR ? d->str : "?");
    return NULL;
}

// Physical address of a domain offset.
static uint32_t to_phys(const domain_t *d, uint32_t addr)
{
    if (d != BUS) return d->phys + addr;
    return addr >= 0x80000000u && addr < 0xc0000000u ? addr & 0x1fffffffu : addr;
}

// Host pointer to `len` bytes at `addr`, all inside one memory; NULL with err set otherwise.
static uint8_t *span(const domain_t *d, int64_t addr, int64_t len, bool write, char *err, size_t n)
{
    if (addr < 0 || len < 0 || (d != BUS && addr + len > d->size) || (d == BUS && addr > 0xffffffffLL)) {
        snprintf(err, n, "address 0x%llx + %lld is outside %s (size 0x%x)", (long long)addr, (long long)len, d->name, d->size);
        return NULL;
    }
    if (write && !d->writable) { snprintf(err, n, "%s is read-only", d->name); return NULL; }
    uint32_t pa = to_phys(d, (uint32_t)addr);
    uint8_t *p = mem_ptr(pa);
    uint8_t *last = len ? mem_ptr(pa + (uint32_t)len - 1) : p;
    if (!p || !last || last - p != len - (len > 0)) {
        snprintf(err, n, "0x%llx is not plain memory (I/O, or the range crosses a boundary)", (long long)addr);
        return NULL;
    }
    if (write && pa >= 0x1fc00000u) { snprintf(err, n, "the boot ROM is read-only"); return NULL; }
    return p;
}

// After writing RAM behind the game's back: the state journal must see the
// pages, and translated code must not run over code that was changed.
static void wrote(const domain_t *d, uint32_t addr, uint8_t *p, uint32_t len)
{
    if (!len) return;
    for (size_t page = (size_t)(p - ram) >> 12; page <= (size_t)(p + len - 1 - ram) >> 12; page++) ram_dirty[page] = 1;
    uint32_t pa = to_phys(d, addr);
    if (pa < rec_code_lo + rec_code_size && pa + len > rec_code_lo) rec_code_gen++;
}

static int width_bytes(const char *w)
{
    if (!w) return 0;
    if (!strcmp(w, "u8")) return 1;
    if (!strcmp(w, "u16")) return 2;
    if (!strcmp(w, "u32")) return 4;
    return 0;
}

static uint32_t get_le(const uint8_t *p, int w)
{
    uint32_t v = 0;
    for (int i = w - 1; i >= 0; i--) v = v << 8 | p[i];
    return v;
}

static void put_le(uint8_t *p, int w, uint32_t v)
{
    for (int i = 0; i < w; i++) p[i] = (uint8_t)(v >> 8 * i);
}

// A value of `width` from a {domain, address, width} spec (observe/stop).
static bool read_spec(const json_t *spec, uint32_t *out, char *err, size_t n)
{
    const domain_t *d = find_domain(spec, err, n);
    int64_t a;
    const json_t *w = json_get(spec, "width");
    int wb = width_bytes(w && w->type == JSON_STR ? w->str : "u8");
    if (!d) return false;
    if (!json_int(json_get(spec, "address"), &a)) { snprintf(err, n, "address required"); return false; }
    if (!wb) { snprintf(err, n, "width must be 'u8', 'u16', or 'u32'"); return false; }
    uint8_t *p = span(d, a, wb, false, err, n);
    if (!p) return false;
    *out = get_le(p, wb);
    return true;
}

/* ---------------------------------------------------------------- */
/* Buttons                                                          */
/* ---------------------------------------------------------------- */

// The cabinet's buttons, with the names other systems' cores use mapped onto
// them so generic button lists still do something sensible.
static const struct { const char *name; int btn; } button_names[] = {
    { "Up", BTN_UP }, { "Down", BTN_DOWN }, { "Left", BTN_LEFT }, { "Right", BTN_RIGHT },
    { "Start", BTN_START }, { "Coin", BTN_COIN }, { "Select", BTN_COIN },
    { "QP", BTN_HQ }, { "MP", BTN_HM }, { "FP", BTN_HF }, { "QK", BTN_LQ }, { "MK", BTN_LM }, { "FK", BTN_LF },
    { "Quick Punch", BTN_HQ }, { "Medium Punch", BTN_HM }, { "Fierce Punch", BTN_HF },
    { "Quick Kick", BTN_LQ }, { "Medium Kick", BTN_LM }, { "Fierce Kick", BTN_LF },
    { "LP", BTN_HQ }, { "HP", BTN_HF }, { "LK", BTN_LQ }, { "HK", BTN_LF },
    { "Y", BTN_HQ }, { "X", BTN_HM }, { "L", BTN_HF }, { "L1", BTN_HF },
    { "B", BTN_LQ }, { "A", BTN_LM }, { "R", BTN_LF }, { "R1", BTN_LF },
};
#define BUTTON_HELP "Up Down Left Right Start Coin QP MP FP QK MK FK (also Y X L / B A R for the punches / kicks)"

static int button_bit(const char *name)
{
    for (size_t i = 0; i < sizeof button_names / sizeof button_names[0]; i++)
        if (!SDL_strcasecmp(name, button_names[i].name)) return button_names[i].btn;
    return -1;
}

// {Name: true, ...} or ["Name", ...] into BTN_* bits per player. A BizHawk
// style "P2 Left" picks the player itself.
static bool parse_buttons(const json_t *b, int player, uint32_t held[2], char *err, size_t n)
{
    if (!b || (b->type != JSON_OBJ && b->type != JSON_ARR)) { snprintf(err, n, "buttons must be an object like {\"Right\":true,\"QP\":true}"); return false; }
    if (player < 1 || player > 2) { snprintf(err, n, "player must be 1 or 2 (got %d)", player); return false; }
    for (int i = 0; i < b->n; i++) {
        const char *name = b->type == JSON_OBJ ? b->keys[i] : b->kids[i].type == JSON_STR ? b->kids[i].str : NULL;
        if (b->type == JSON_OBJ && !json_truthy(&b->kids[i])) continue;
        if (!name) { snprintf(err, n, "button names must be strings"); return false; }
        int p = player - 1;
        if ((name[0] == 'P' || name[0] == 'p') && (name[1] == '1' || name[1] == '2') && name[2] == ' ') { p = name[1] - '1'; name += 3; }
        int bit = button_bit(name);
        if (bit < 0) { snprintf(err, n, "unknown button \"%s\"; buttons: " BUTTON_HELP, name); return false; }
        held[p] |= 1u << bit;
    }
    return true;
}

static int param_player(const json_t *p)
{
    int64_t v;
    return json_int(json_get(p, "player"), &v) ? (int)v : 1;
}

/* ---------------------------------------------------------------- */
/* Commands that take frames                                        */
/* ---------------------------------------------------------------- */

enum { OP_NONE, OP_ADVANCE, OP_SEQUENCE };
static struct {
    int kind;
    sbuf_t id;                  // the command's id, as JSON
    json_t *msg;                // the command, kept while the frames run
    int remaining;              // OP_ADVANCE
    const json_t *frames;       // OP_SEQUENCE
    int count;
    int shot_every;
    char dir[1024], prefix[128];
    const json_t *observe, *stop;
    uint32_t stop_initial;
    bool stopped;
    sbuf_t obs;                 // observations so far, comma separated
    char err[256];              // a failure while running: ends the command with it
} op;

static void finish_result(const char *id, const char *result);
static void finish_error(const char *id, int code, const char *msg);

static void op_clear(void)
{
    json_free(op.msg);
    sb_free(&op.id);
    sb_free(&op.obs);
    memset(&op, 0, sizeof op);
}

static bool write_png(const char *path)
{
    static uint32_t px[320 * 240];
    to_rgb(px);
    return png_write(path, px, 320, 240);
}

static void observe(void)
{
    sbuf_t *b = &op.obs;
    if (b->len) sb_printf(b, ",");
    sb_printf(b, "{\"frame_offset\":%d", op.count);
    if (op.shot_every) {
        char path[1400];
        snprintf(path, sizeof path, "%s/%s-%04d.png", op.dir, op.prefix, op.count);
        if (!write_png(path)) snprintf(op.err, sizeof op.err, "could not write %.200s", path);
        sb_printf(b, ",\"path\":");
        sb_str(b, path);
    }
    if (op.observe) {
        sb_printf(b, ",\"memory\":{");
        for (int i = 0; i < op.observe->n; i++) {
            const json_t *spec = &op.observe->kids[i];
            const json_t *name = json_get(spec, "name");
            uint32_t v = 0;
            char e[200];
            if (!read_spec(spec, &v, e, sizeof e)) snprintf(op.err, sizeof op.err, "observe_memory[%d]: %s", i, e);
            if (i) sb_printf(b, ",");
            if (name && name->type == JSON_STR) sb_str(b, name->str);
            else sb_printf(b, "\"%d\"", i);
            sb_printf(b, ":%u", v);
        }
        sb_printf(b, "}");
    }
    sb_printf(b, "}");
}

static void op_finish(void)
{
    if (op.err[0]) { finish_error(op.id.s, -32603, op.err); op_clear(); return; }
    sbuf_t r = { 0 };
    if (op.kind == OP_ADVANCE) sb_printf(&r, "%llu", (unsigned long long)machine_frame());
    else {
        sb_printf(&r, "{\"played\":%d,\"final_framecount\":%llu,\"observations\":[%s],\"stopped_early\":%s",
                  op.count, (unsigned long long)machine_frame(), op.obs.s ? op.obs.s : "", op.stopped ? "true" : "false");
        if (op.stopped) sb_printf(&r, ",\"stop_reason\":\"memory_changed\"");
        sb_printf(&r, "}");
    }
    finish_result(op.id.s, r.s);
    sb_free(&r);
    op_clear();
}

bool bridge_busy(void) { return op.kind != OP_NONE; }

void bridge_frame_inputs(uint32_t held[2])
{
    if (!enabled) return;
    held[0] |= oneshot[0];
    held[1] |= oneshot[1];
    oneshot[0] = oneshot[1] = 0;
    if (op.kind == OP_SEQUENCE && op.count < op.frames->n) {
        const json_t *f = &op.frames->kids[op.count];
        uint32_t h[2] = { 0, 0 };
        char e[200];
        const json_t *b = json_get(f, "buttons");
        if (b && !parse_buttons(b, param_player(f), h, e, sizeof e)) snprintf(op.err, sizeof op.err, "frames[%d]: %s", op.count, e);
        held[0] |= h[0];
        held[1] |= h[1];
    }
}

void bridge_frame_done(void)
{
    if (!enabled) return;
    if (op.kind == OP_ADVANCE) {
        if (--op.remaining <= 0) op_finish();
        return;
    }
    if (op.kind != OP_SEQUENCE) return;
    op.count++;
    bool observing = op.shot_every || op.observe;
    if (op.stop) {
        uint32_t v;
        char e[200];
        if (!read_spec(op.stop, &v, e, sizeof e)) snprintf(op.err, sizeof op.err, "stop_on_memory_change: %s", e);
        else if (v != op.stop_initial) {
            op.stopped = true;
            if (observing) observe();
            op_finish();
            return;
        }
    }
    int every = op.shot_every ? op.shot_every : 0xffff;
    if (observing && (op.count % every == 0 || op.count == op.frames->n)) observe();
    if (op.count >= op.frames->n || op.err[0]) op_finish();
}

/* ---------------------------------------------------------------- */
/* Commands                                                         */
/* ---------------------------------------------------------------- */

typedef struct { const json_t *p; sbuf_t *out; char *err; size_t errn; const json_t *msg; } call_t;
#define FAIL(...) do { snprintf(c->err, c->errn, __VA_ARGS__); return false; } while (0)

static bool no_netplay(call_t *c)
{
    if (hk.netplay && hk.netplay()) { snprintf(c->err, c->errn, "not available during netplay"); return false; }
    return true;
}

static bool cmd_ping(call_t *c) { sb_str(c->out, "pong"); return true; }

static void domain_list(sbuf_t *b)
{
    sb_printf(b, "[");
    for (int i = 0; i < NDOMAINS; i++) { if (i) sb_printf(b, ","); sb_str(b, domains[i].name); }
    sb_printf(b, "]");
}

static bool cmd_list_memory_domains(call_t *c) { domain_list(c->out); return true; }

static bool cmd_get_info(call_t *c)
{
    sbuf_t *b = c->out;
    int v = machine_version();
    char name[256];
    snprintf(name, sizeof name, "%s (%s%s%s)", game.product, game.title, v >= 0 ? " " : "", v >= 0 ? game.versions[v].label : "");
    sb_printf(b, "{\"rom_name\":");
    sb_str(b, name);
    if (v >= 0) sb_printf(b, ",\"rom_hash\":\"%08X\"", game.versions[v].crc);
    sb_printf(b, ",\"framecount\":%llu,\"memory_domains\":", (unsigned long long)machine_frame());
    domain_list(b);
    sb_printf(b, ",\"current_memory_domain\":\"RAM2\",\"game\":");
    sb_str(b, game.id);
    sb_printf(b, ",\"paused\":%s,\"buttons\":", hk.is_paused && hk.is_paused() ? "true" : "false");
    sb_str(b, BUTTON_HELP);
    // the RAM2 offsets the program already knows for this game
    sb_printf(b, ",\"ram_map\":{");
    const struct { const char *k; uint32_t v; } m[] = {
        { "credits", game.credits }, { "health_p1", game.health_p1 }, { "health_step", game.health_step },
        { "bars_p1", game.bars_p1 }, { "fighter_p1", game.fighter_p1 }, { "power_p1", game.power_p1 },
        { "timer_tick", game.timer_tick }, { "timer_ones", game.timer_ones }, { "timer_tens", game.timer_tens },
        { "vars", game.vars }, { "vars_len", game.vars_len },
    };
    bool first = true;
    for (size_t i = 0; i < sizeof m / sizeof m[0]; i++)
        if (m[i].v) { sb_printf(b, "%s\"%s\":%u", first ? "" : ",", m[i].k, m[i].v); first = false; }
    sb_printf(b, "},\"capabilities\":{\"framecount\":true,\"pause\":true,\"unpause\":true,\"frameadvance\":true,"
                 "\"reboot_core\":true,\"screenshot\":true,\"savestate_save\":true,\"savestate_load\":true,"
                 "\"joypad_set\":true,\"memory_read_u8\":true,\"memory_write_u8\":true,"
                 "\"memory_get_memorydomain_list\":true,\"memory_get_memorydomainsize\":true}}");
    return true;
}

static bool cmd_read(call_t *c, int w)
{
    const domain_t *d = find_domain(c->p, c->err, c->errn);
    int64_t a;
    if (!d) return false;
    if (!json_int(json_get(c->p, "address"), &a)) FAIL("address required");
    uint8_t *p = span(d, a, w, false, c->err, c->errn);
    if (!p) return false;
    sb_printf(c->out, "%u", get_le(p, w));
    return true;
}
static bool cmd_read8(call_t *c)  { return cmd_read(c, 1); }
static bool cmd_read16(call_t *c) { return cmd_read(c, 2); }
static bool cmd_read32(call_t *c) { return cmd_read(c, 4); }

static bool cmd_write(call_t *c, int w)
{
    const domain_t *d = find_domain(c->p, c->err, c->errn);
    int64_t a, v;
    if (!d || !no_netplay(c)) return false;
    if (!json_int(json_get(c->p, "address"), &a)) FAIL("address required");
    if (!json_int(json_get(c->p, "value"), &v)) FAIL("value required");
    if (v < 0 || (w < 4 && v >> 8 * w) || v > 0xffffffffLL) FAIL("value %lld does not fit in %d byte(s)", (long long)v, w);
    uint8_t *p = span(d, a, w, true, c->err, c->errn);
    if (!p) return false;
    put_le(p, w, (uint32_t)v);
    wrote(d, (uint32_t)a, p, (uint32_t)w);
    sb_printf(c->out, "true");
    return true;
}
static bool cmd_write8(call_t *c)  { return cmd_write(c, 1); }
static bool cmd_write16(call_t *c) { return cmd_write(c, 2); }
static bool cmd_write32(call_t *c) { return cmd_write(c, 4); }

static bool cmd_read_range(call_t *c)
{
    const domain_t *d = find_domain(c->p, c->err, c->errn);
    int64_t a, n;
    if (!d) return false;
    if (!json_int(json_get(c->p, "address"), &a)) FAIL("address required");
    if (!json_int(json_get(c->p, "length"), &n) || n < 1) FAIL("length required");
    if (n > RANGE_MAX) FAIL("length exceeds %d byte limit", RANGE_MAX);
    uint8_t *p = span(d, a, n, false, c->err, c->errn);
    if (!p) return false;
    sb_printf(c->out, "[");
    for (int64_t i = 0; i < n; i++) sb_printf(c->out, i ? ",%u" : "%u", p[i]);
    sb_printf(c->out, "]");
    return true;
}

static bool cmd_write_range(call_t *c)
{
    const domain_t *d = find_domain(c->p, c->err, c->errn);
    const json_t *bytes = json_get(c->p, "bytes");
    int64_t a;
    if (!d || !no_netplay(c)) return false;
    if (!json_int(json_get(c->p, "address"), &a)) FAIL("address required");
    if (!bytes || bytes->type != JSON_ARR) FAIL("bytes required");
    if (bytes->n > RANGE_MAX) FAIL("byte count exceeds %d limit", RANGE_MAX);
    for (int i = 0; i < bytes->n; i++) {
        int64_t v;
        if (!json_int(&bytes->kids[i], &v) || v < 0 || v > 255) FAIL("bytes[%d] is not 0-255", i);
    }
    uint8_t *p = span(d, a, bytes->n, true, c->err, c->errn);
    if (!p) return false;
    for (int i = 0; i < bytes->n; i++) { int64_t v; json_int(&bytes->kids[i], &v); p[i] = (uint8_t)v; }
    wrote(d, (uint32_t)a, p, (uint32_t)bytes->n);
    sb_printf(c->out, "{\"written\":%d}", bytes->n);
    return true;
}

// Cheat-Engine style: a first scan sweeps a window, a next scan keeps the
// given offsets that still hold the value.
static bool cmd_search_memory(call_t *c)
{
    const domain_t *d = find_domain(c->p, c->err, c->errn);
    const json_t *wj = json_get(c->p, "width"), *addrs = json_get(c->p, "addresses");
    const char *wname = wj && wj->type == JSON_STR ? wj->str : "u16";
    int w = width_bytes(wname);
    int64_t value, cap = 200;
    if (!d) return false;
    if (!w) FAIL("width must be 'u8', 'u16', or 'u32' (got %s)", wname);
    if (!json_int(json_get(c->p, "value"), &value)) FAIL("value required");
    uint32_t max = w == 4 ? 0xffffffffu : (1u << 8 * w) - 1;
    if (value < 0 || value > max) FAIL("value %lld out of range for width %s (0..%u)", (long long)value, wname, max);
    json_int(json_get(c->p, "max_results"), &cap);
    if (cap < 1) cap = 1;
    if (cap > SEARCH_MAX) cap = SEARCH_MAX;
    sbuf_t *b = c->out;
    int64_t total = 0, kept = 0;

    if (addrs) {
        if (addrs->type != JSON_ARR) FAIL("addresses must be an array of domain offsets");
        sb_printf(b, "{\"mode\":\"next\",\"addresses\":[");
        for (int i = 0; i < addrs->n; i++) {
            int64_t a;
            char e[200];
            uint8_t *p = json_int(&addrs->kids[i], &a) ? span(d, a, w, false, e, sizeof e) : NULL;
            if (!p || get_le(p, w) != value) continue;
            if (kept < cap) sb_printf(b, kept++ ? ",%lld" : "%lld", (long long)a);
            total++;
        }
        sb_printf(b, "],\"count\":%lld,\"candidates\":%d,\"truncated\":%s}", (long long)total, addrs->n, total > kept ? "true" : "false");
        return true;
    }

    if (d == BUS) FAIL("a first scan needs a memory domain: RAM2, RAM0 or ROM");
    const json_t *al = json_get(c->p, "aligned");
    bool aligned = !al || json_truthy(al);
    int64_t start = 0, len;
    json_int(json_get(c->p, "start"), &start);
    if (start < 0 || start >= d->size) FAIL("start must be within %s (0..0x%x)", d->name, d->size - 1);
    if (!json_int(json_get(c->p, "length"), &len) || start + len > d->size) len = d->size - start;
    if (len < w) FAIL("scan range smaller than one %s value", wname);
    const uint8_t *p = span(d, start, len, false, c->err, c->errn);
    if (!p) return false;
    sb_printf(b, "{\"mode\":\"first\",\"addresses\":[");
    for (int64_t o = 0; o <= len - w; o += aligned ? w : 1) {
        if (get_le(p + o, w) != value) continue;
        if (kept < cap) sb_printf(b, kept++ ? ",%lld" : "%lld", (long long)(start + o));
        total++;
    }
    sb_printf(b, "],\"count\":%lld,\"scanned\":%lld,\"truncated\":%s}", (long long)total, (long long)len, total > kept ? "true" : "false");
    return true;
}

static bool cmd_press_buttons(call_t *c)
{
    uint32_t h[2] = { 0, 0 };
    if (!no_netplay(c) || !parse_buttons(json_get(c->p, "buttons"), param_player(c->p), h, c->err, c->errn)) return false;
    oneshot[0] |= h[0];
    oneshot[1] |= h[1];
    sb_printf(c->out, "true");
    return true;
}

static bool cmd_press_buttons_multi(call_t *c)
{
    const json_t *players = json_get(c->p, "players");
    uint32_t h[2] = { 0, 0 };
    if (!no_netplay(c)) return false;
    if (!players || players->type != JSON_ARR) FAIL("players required (array of {player, buttons})");
    sb_printf(c->out, "{\"players\":[");
    for (int i = 0; i < players->n; i++) {
        const json_t *e = &players->kids[i];
        if (!parse_buttons(json_get(e, "buttons"), param_player(e), h, c->err, c->errn)) return false;
        sb_printf(c->out, i ? ",%d" : "%d", param_player(e));
    }
    sb_printf(c->out, "]}");
    oneshot[0] |= h[0];
    oneshot[1] |= h[1];
    return true;
}

static void make_dirs(const char *path)
{
    char p[1024];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/' || *s == '\\') { char k = *s; *s = 0; make_dir(p); *s = k; }
    make_dir(p);
}

static bool cmd_play_input_sequence(call_t *c)
{
    const json_t *frames = json_get(c->p, "frames");
    if (!no_netplay(c)) return false;
    if (!frames || frames->type != JSON_ARR) FAIL("frames required (array of {buttons, player?} objects)");
    // check every frame's buttons now rather than fail halfway
    for (int i = 0; i < frames->n; i++) {
        uint32_t h[2] = { 0, 0 };
        char e[200];
        const json_t *b = json_get(&frames->kids[i], "buttons");
        if (b && !parse_buttons(b, param_player(&frames->kids[i]), h, e, sizeof e)) FAIL("frames[%d]: %s", i, e);
    }
    int64_t every = 0;
    json_int(json_get(c->p, "screenshot_every"), &every);
    const json_t *dir = json_get(c->p, "screenshot_dir"), *prefix = json_get(c->p, "screenshot_prefix");
    const json_t *obs = json_get(c->p, "observe_memory"), *stop = json_get(c->p, "stop_on_memory_change");
    if (obs && obs->type != JSON_ARR) FAIL("observe_memory must be an array of {name, domain, address, width}");
    for (int i = 0; obs && i < obs->n; i++) {
        uint32_t v;
        char e[200];
        if (!read_spec(&obs->kids[i], &v, e, sizeof e)) FAIL("observe_memory[%d]: %s", i, e);
    }
    uint32_t initial = 0;
    if (stop) { char e[200]; if (!read_spec(stop, &initial, e, sizeof e)) FAIL("stop_on_memory_change: %s", e); }

    op.kind = OP_SEQUENCE;
    op.frames = frames;
    op.shot_every = every > 0 ? (int)every : 0;
    if (dir && dir->type == JSON_STR) snprintf(op.dir, sizeof op.dir, "%s", dir->str);
    else snprintf(op.dir, sizeof op.dir, "%sscreenshots/bridge", data_dir());
    snprintf(op.prefix, sizeof op.prefix, "%s", prefix && prefix->type == JSON_STR ? prefix->str : "obs");
    if (op.shot_every) make_dirs(op.dir);
    op.observe = obs && obs->n ? obs : NULL;
    op.stop = stop;
    op.stop_initial = initial;
    return true;
}

static bool cmd_pause(call_t *c)   { if (!no_netplay(c)) return false; hk.set_paused(true);  sb_printf(c->out, "true"); return true; }
static bool cmd_unpause(call_t *c) { if (!no_netplay(c)) return false; hk.set_paused(false); sb_printf(c->out, "true"); return true; }

static bool cmd_frame_advance(call_t *c)
{
    int64_t n = 1;
    if (!no_netplay(c)) return false;
    json_int(json_get(c->p, "count"), &n);
    if (n < 1 || n > 1000000) FAIL("count must be 1..1000000");
    op.kind = OP_ADVANCE;
    op.remaining = (int)n;
    return true;
}

static bool cmd_reset(call_t *c)
{
    if (!no_netplay(c)) return false;
    hk.reset();
    sb_printf(c->out, "true");
    return true;
}

static const char *param_path(call_t *c)
{
    const json_t *p = json_get(c->p, "path");
    return p && p->type == JSON_STR && *p->str ? p->str : NULL;
}

static bool cmd_screenshot(call_t *c)
{
    const char *path = param_path(c);
    if (!path) FAIL("path required (a .png file to write)");
    if (!write_png(path)) FAIL("could not write %s", path);
    sb_str(c->out, path);
    return true;
}

static bool cmd_save_state(call_t *c)
{
    const char *path = param_path(c);
    if (!path) FAIL("path required (states are files)");
    if (!state_save_file(path)) FAIL("could not save a state to %s", path);
    sb_printf(c->out, "{\"path\":");
    sb_str(c->out, path);
    sb_printf(c->out, "}");
    return true;
}

static bool cmd_load_state(call_t *c)
{
    const char *path = param_path(c);
    if (!no_netplay(c)) return false;
    if (!path) FAIL("path required");
    if (!hk.load_state(path)) FAIL("could not load %s (missing, or from another game version or build)", path);
    sb_printf(c->out, "{\"path\":");
    sb_str(c->out, path);
    sb_printf(c->out, "}");
    return true;
}

static const struct { const char *name; bool (*fn)(call_t *); } handlers[] = {
    { "ping", cmd_ping }, { "get_info", cmd_get_info },
    { "read8", cmd_read8 }, { "read16", cmd_read16 }, { "read32", cmd_read32 },
    { "write8", cmd_write8 }, { "write16", cmd_write16 }, { "write32", cmd_write32 },
    { "read_range", cmd_read_range }, { "write_range", cmd_write_range },
    { "search_memory", cmd_search_memory }, { "list_memory_domains", cmd_list_memory_domains },
    { "press_buttons", cmd_press_buttons }, { "press_buttons_multi", cmd_press_buttons_multi },
    { "play_input_sequence", cmd_play_input_sequence },
    { "pause", cmd_pause }, { "unpause", cmd_unpause }, { "frame_advance", cmd_frame_advance },
    { "reset", cmd_reset }, { "screenshot", cmd_screenshot },
    { "save_state", cmd_save_state }, { "load_state", cmd_load_state },
};

/* ---------------------------------------------------------------- */
/* Connection                                                       */
/* ---------------------------------------------------------------- */

static void finish_result(const char *id, const char *result)
{
    sb_free(&pending);
    sb_printf(&pending, "RESULT {\"id\":%s,\"result\":%s}", id ? id : "null", result && *result ? result : "null");
    have_pending = true;
}

static void finish_error(const char *id, int code, const char *msg)
{
    sb_free(&pending);
    sb_printf(&pending, "RESULT {\"id\":%s,\"error\":{\"code\":%d,\"message\":", id ? id : "null", code);
    sb_str(&pending, msg);
    sb_printf(&pending, "}}");
    have_pending = true;
}

static void handle_command(const char *line)
{
    json_t *msg = json_parse(line);
    if (!msg || msg->type != JSON_OBJ) { json_free(msg); finish_error(NULL, -32700, "parse error"); return; }
    sbuf_t id = { 0 };
    sb_json(&id, json_get(msg, "id"));
    const json_t *method = json_get(msg, "method");
    if (!method || method->type != JSON_STR) {
        finish_error(id.s, -32600, "missing method field");
        json_free(msg); sb_free(&id);
        return;
    }
    for (size_t i = 0; i < sizeof handlers / sizeof handlers[0]; i++) {
        if (strcmp(method->str, handlers[i].name)) continue;
        static const json_t empty = { .type = JSON_OBJ };
        const json_t *params = json_get(msg, "params");
        sbuf_t out = { 0 };
        char err[512] = "";
        call_t c = { params ? params : &empty, &out, err, sizeof err, msg };
        if (!handlers[i].fn(&c)) {
            op_clear();
            finish_error(id.s, -32603, err[0] ? err : "failed");
        } else if (op.kind != OP_NONE) {   // runs over frames: the answer comes when it's done
            op.id = id;
            op.msg = msg;
            sb_free(&out);
            if (op.kind == OP_SEQUENCE && !op.frames->n) op_finish();
            return;
        } else finish_result(id.s, out.s);
        sb_free(&out);
        json_free(msg); sb_free(&id);
        return;
    }
    char m[300];
    snprintf(m, sizeof m, "unknown method: %s", method->str);
    finish_error(id.s, -32601, m);
    json_free(msg); sb_free(&id);
}

static void disconnect(const char *why)
{
    if (sock != BAD_SOCK) close_sock(sock);
    sock = BAD_SOCK;
    if (connected) { fprintf(stderr, "bridge: disconnected (%s)\n", why); osd_message("Bridge disconnected"); }
    connected = connecting = awaiting = false;
    op_clear();                 // nobody is left to answer
    sb_free(&rx); sb_free(&tx); sb_free(&pending);
    have_pending = false;
    oneshot[0] = oneshot[1] = 0;
    next_try = SDL_GetTicks() + RETRY_MS;
}

static void set_nonblocking(sock_t s)
{
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(s, FIONBIO, &nb);
#else
    fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK);
#endif
}

static void try_connect(void)
{
    struct addrinfo hints = { 0 }, *res = NULL;
    char ps[16];
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(ps, sizeof ps, "%d", port);
    next_try = SDL_GetTicks() + RETRY_MS;
    if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) return;
    sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (sock == BAD_SOCK) { freeaddrinfo(res); return; }
    set_nonblocking(sock);
    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);   // one small line per frame
    int r = connect(sock, res->ai_addr, (int)res->ai_addrlen);
    freeaddrinfo(res);
    if (r == 0) connected = true;
    else if (would_block()) connecting = true;
    else { close_sock(sock); sock = BAD_SOCK; }
    if (connected) { fprintf(stderr, "bridge: connected to %s:%d\n", host, port); osd_message("Bridge connected"); }
}

static void check_connecting(void)
{
    fd_set w, e;
    FD_ZERO(&w); FD_ZERO(&e);
    FD_SET(sock, &w); FD_SET(sock, &e);
    struct timeval tv = { 0, 0 };
    if (select((int)sock + 1, NULL, &w, &e, &tv) <= 0) {
        if (SDL_TICKS_PASSED(SDL_GetTicks(), next_try)) { close_sock(sock); sock = BAD_SOCK; connecting = false; next_try = SDL_GetTicks() + RETRY_MS; }
        return;
    }
    int err = 0;
    socklen_t n = sizeof err;
    getsockopt(sock, SOL_SOCKET, SO_ERROR, (char *)&err, &n);
    connecting = false;
    if (err || FD_ISSET(sock, &e)) { close_sock(sock); sock = BAD_SOCK; next_try = SDL_GetTicks() + RETRY_MS; return; }
    connected = true;
    fprintf(stderr, "bridge: connected to %s:%d\n", host, port);
    osd_message("Bridge connected");
}

static bool flush_tx(void)
{
    while (tx.len) {
        int n = (int)send(sock, tx.s, (int)tx.len, 0);
        if (n < 0) { if (would_block()) return true; disconnect("send failed"); return false; }
        memmove(tx.s, tx.s + n, tx.len - (size_t)n);
        tx.len -= (size_t)n;
    }
    return true;
}

// One line to the server, framed as BizHawk frames it: "<bytes> <message>\n".
static void send_line(const char *msg)
{
    sb_printf(&tx, "%u %s\n", (unsigned)strlen(msg) + 1, msg);
    awaiting = true;
    flush_tx();
}

static bool read_socket(void)
{
    char buf[65536];
    for (;;) {
        int n = (int)recv(sock, buf, sizeof buf, 0);
        if (n > 0) {
            sb_printf(&rx, "%.*s", n, buf);
            if (rx.len > MAX_LINE) { disconnect("line too long"); return false; }
            continue;
        }
        if (n == 0) { disconnect("closed by the server"); return false; }
        if (would_block()) return true;
        disconnect("receive failed");
        return false;
    }
}

// The server's reply to our last line: "NONE", or a command.
static void handle_line(char *line)
{
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = 0;
    char *p = line;
    while (isdigit((unsigned char)*p)) p++;
    if (p > line && *p == ' ') line = p + 1;            // BizHawk's length prefix
    if (!*line) return;
    awaiting = false;
    if (!strcmp(line, "NONE")) return;
    if (!strncmp(line, "ERROR", 5)) { fprintf(stderr, "bridge: server says %s\n", line); return; }
    if (op.kind != OP_NONE) { fprintf(stderr, "bridge: command ignored while another runs\n"); return; }
    handle_command(line);
}

void bridge_poll(void)
{
    if (!enabled) return;
    if (!connected) {
        if (connecting) check_connecting();
        else if (SDL_TICKS_PASSED(SDL_GetTicks(), next_try)) try_connect();
        if (!connected) return;
    }
    if (!flush_tx() || !read_socket()) return;
    char *nl;
    while (rx.len && (nl = memchr(rx.s, '\n', rx.len))) {
        *nl = 0;
        size_t used = (size_t)(nl - rx.s) + 1;
        char *line = malloc(used);
        if (!line) break;
        memcpy(line, rx.s, used);
        memmove(rx.s, rx.s + used, rx.len - used);
        rx.len -= used;
        rx.s[rx.len] = 0;
        handle_line(line);
        free(line);
        if (!connected) return;
    }
    // Next round trip: the answer if there is one, else ask for work. A
    // command still running its frames answers when it ends.
    if (!awaiting && op.kind == OP_NONE) {
        if (have_pending) { send_line(pending.s); sb_free(&pending); have_pending = false; }
        else send_line("READY");
    }
}

void bridge_start(const char *ip, int p, const bridge_hooks_t *hooks)
{
#ifdef _WIN32
    static bool wsa;
    if (!wsa) { WSADATA w; if (WSAStartup(MAKEWORD(2, 2), &w)) return; wsa = true; }
#endif
    hk = *hooks;
    snprintf(host, sizeof host, "%s", ip && *ip ? ip : "127.0.0.1");
    port = p > 0 ? p : 8766;
    enabled = true;
    next_try = SDL_GetTicks();
    fprintf(stderr, "bridge: connecting to %s:%d (mcp-bizhawk protocol)\n", host, port);
}

void bridge_stop(void)
{
    if (!enabled) return;
    disconnect("quitting");
    enabled = false;
}

bool bridge_enabled(void) { return enabled; }
