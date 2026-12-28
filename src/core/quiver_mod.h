/* quiver_mod.h - Quiver mod SDK: live options and metrics for mods running inside a game.
 *
 * Protocol 3 (design: Quiver's design/MOD-CONFIG.md section 5, design/SIGHT-HUD.md
 * sections 3.6 and 3.14, design/SIGHT.md section 15 for the stereo layout, design/TOUCH-SDK.md
 * for touch controls on a phone, 3.2, the game's UI regions, 3.3, tappable items among
 * them, 3.4, and scroll groups and sliders, 3.5; whole sentences as text values, 3.6;
 * why a mod draws in 2D, 3.7).
 * Single header, C89/C99/C++, Windows only (MinGW and MSVC), kernel32 only: no CRT calls, no
 * allocation on the hot path, no locks on the hot path.
 *
 * Use it in exactly one .c/.cpp file of your DLL:
 *
 *     #define QUIVER_MOD_VERSION "v5"          optional: your mod's version, shown by Quiver
 *     #define QUIVER_MOD_IMPLEMENTATION
 *     #include "quiver_mod.h"
 *
 * and include it without QUIVER_MOD_IMPLEMENTATION anywhere else.
 *
 * Behaviour:
 *  - Not running under Quiver (no QUIVER_MODS_PIPE in the environment): quiver_open()
 *    returns a handle on which every call does nothing and returns at once. No thread,
 *    no pipe, no allocation.
 *  - Under Quiver: one background thread owns the pipe. It connects, says hello, resends
 *    your declarations, sends metric values at most 10 times a second, and reconnects
 *    quietly (with a backoff) whenever the pipe goes away. Game threads never touch the
 *    pipe: they write into fixed slots and queues the thread drains. When those are full,
 *    or the pipe is slow, data is dropped (and counted), never waited for.
 *  - Never returns NULL; every function accepts NULL and the no-op handle.
 *  - All strings are UTF-8. Invalid UTF-8 is replaced, text values are cut at 160 bytes
 *    (48 before 3.6, and by a Quiver from before it).
 *
 * Threads: quiver_gauge/count/state/text/mark/frame_submit/sample may be called from any
 * thread at any rate; quiver_touch_layout/quiver_touch_context/quiver_touch_ui from any thread.
 * Callbacks run on the SDK thread, or, with QUIVER_POLL, inside quiver_poll() on your
 * thread. quiver_open() is safe in DllMain(DLL_PROCESS_ATTACH); quiver_close() is not
 * meant for DllMain (at process exit, just don't call it).
 *
 * Licence: 0BSD. Permission to use, copy, modify, and/or distribute this software for any
 * purpose with or without fee is hereby granted. THE SOFTWARE IS PROVIDED "AS IS" AND THE
 * AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD TO THIS SOFTWARE.
 */
#ifndef QUIVER_MOD_H
#define QUIVER_MOD_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QUIVER_MOD_PROTOCOL 3
#define QUIVER_MOD_SDK "quiver_mod.h 3.7"

typedef struct quiver_mod quiver_mod; /* opaque */

/* ---- Options (MOD-CONFIG) ---------------------------------------------------------- */

typedef struct quiver_value {
    const char *id;   /* option id, e.g. "world.npc_density" */
    const char *text; /* as your file would hold it, e.g. "4" */
    const char *json; /* the typed value as JSON, e.g. "4", "\"d3d12\"", "false" */
} quiver_value;

/* A batch of values Quiver wants applied (someone changed them in the app, the CLI, an
 * agent or the in-game overlay). Strings are valid during the call only. Return 0 to
 * accept; non-zero rejects every value of the batch not otherwise named. Call
 * quiver_reject() first to refuse single values with a reason. Quiver reports a value as
 * applied live only after this returns and accepts it. */
typedef int (*quiver_on_values)(void *user, const quiver_value *values, int count);
/* Run an action ([action.<id>] in quiver-options.toml). `arg` may be NULL. */
typedef void (*quiver_on_action)(void *user, const char *action_id, const char *arg);

enum {
    QUIVER_POLL = 1u << 0,        /* callbacks run inside quiver_poll() on your thread
                                     (e.g. where you already reload your config);
                                     default: on the SDK thread */
    QUIVER_NO_SNAPSHOT = 1u << 1  /* don't deliver the values Quiver connects with as a
                                     callback (quiver_get() still knows them) */
};

enum { QUIVER_LOG_ERROR = 0, QUIVER_LOG_WARN = 1, QUIVER_LOG_INFO = 2, QUIVER_LOG_DEBUG = 3 };

/* Start talking to Quiver if the game runs under it. `surface` is your schema's surface id
 * ([a-z][a-z0-9_-], at most 48 bytes), which is also your metrics' namespace.
 * `schema_utf8` may be NULL (Quiver uses the quiver-options.toml your version ships). */
quiver_mod *quiver_open(const char *surface, const char *schema_utf8, unsigned flags);
/* 1 while connected and greeted by Quiver. */
int quiver_connected(const quiver_mod *m);

void quiver_on_values_cb(quiver_mod *m, quiver_on_values cb, void *user);
void quiver_on_action_cb(quiver_mod *m, quiver_on_action cb, void *user);
/* Declare an option you apply live (at least 1 per option id; up to 128). Quiver sends
 * `set` only for these; others are saved and apply when your mod next reads its file. */
int quiver_handle_option(quiver_mod *m, const char *id);
/* Inside a quiver_on_values callback: refuse one value, with a reason shown to the user. */
void quiver_reject(quiver_mod *m, const char *id, const char *reason);
/* The last value Quiver gave (at connect or since) or you reported with quiver_changed().
 * Copies its text into buf (always NUL-terminated); returns 1, or 0 if unknown. */
int quiver_get(quiver_mod *m, const char *id, char *buf, int buf_len);
/* You changed a value yourself. persist=1: from your own menu (saved to the profile);
 * persist=0: runtime state such as a hotkey flip (shown, not saved). */
void quiver_changed(quiver_mod *m, const char *id, const char *text, int persist);
/* Shortcut: declares (once) a `text` metric named `id` and sets it. */
void quiver_readout(quiver_mod *m, const char *id, const char *text);
/* A line in Quiver's session log (at most 10 a second get through). */
void quiver_log(quiver_mod *m, int level, const char *text);
/* QUIVER_POLL mode: deliver pending callbacks now. Cheap when there are none. */
void quiver_poll(quiver_mod *m);
/* Say bye and stop the SDK thread (waits up to a second). The handle is gone after. */
void quiver_close(quiver_mod *m);

/* ---- Stereo (protocol 3; Quiver's design/SIGHT.md section 15) ---------------------- */

/* How the frames your game presents pack two eyes, so Quiver's in-game HUD and Sight panel
 * are drawn once per eye (same place in both: zero disparity) instead of across the seam,
 * and clicks in the panel land in the eye the pointer is over. `layout` is HypXRland's
 * `stereo:<layout>` grammar, with or without the prefix:
 *   "sbs"  the frame is 2x wide, each half an eye at 1:1 (left eye left)
 *   "hsbs" the frame is the window's width, each half an eye squeezed 2:1 horizontally
 *   "tab"  the frame is 2x tall, each half an eye at 1:1 (left eye on top)
 *   "htab" the frame is the window's height, each half an eye squeezed 2:1 vertically
 *   "mono" not packed (also "off")
 * NULL or "auto" withdraws your word, and the game's `sight.stereo` setting applies again.
 * Say what the presented image is, not whether stereo rendering is on: with packed output
 * on and stereo off (both halves the same) it is still "sbs"/"hsbs". Call it at start-up
 * and whenever the packing changes; any thread, cheap (no pipe I/O: the SDK thread sends
 * the latest value, and sends it again after a reconnect). While your connection is up your
 * word wins over the setting. Returns 1 if `layout` is one of the above, else 0 (nothing
 * changes). Under a Quiver older than protocol 3 it is kept but never sent. */
int quiver_set_stereo_layout(quiver_mod *m, const char *layout);

/* The same, with why (3.7): for a mod that was to draw in 3D and says "mono". Quiver tells the
 * player, once for each `text`. `code` is one of these, NULL, or one of your own:
 *   "wrong-monitor"  the game takes another monitor for its own
 *   "not-filling"    the window doesn't cover the monitor, or has another shape
 *   "not-ready"      starting, or changing over: Quiver shows nothing
 *   "off"            3D is switched off: Quiver shows nothing
 * `text` is one plain sentence for the player, at most 200 characters, or NULL. The plain call
 * takes the reason back. A Quiver from before 3.7 gets the layout and ignores the rest. */
int quiver_set_stereo_layout_reason(quiver_mod *m, const char *layout, const char *code, const char *text);

/* ---- Touch controls (3.2; Quiver's design/TOUCH-SDK.md) ---------------------------- */

/* When the game streams to a phone, the phone draws your touch layout (JSON data, never
 * code) around the picture, and sends the actions it binds back here. All sizes are points.
 * Under a Quiver older than 3.2 nothing is sent and the callbacks never run. */

typedef struct quiver_rect { float x, y, w, h; } quiver_rect;
typedef struct quiver_viewport {
    const char *orientation;   /* "portrait", "landscape_left", "landscape_right", "" = no touch client */
    const char *hand;          /* "both", "left", "right" */
    float screen_w, screen_h, scale;
    quiver_rect safe, video;
    int free_count; const char *const *free_names; const quiver_rect *free; /* "leading", "trailing", "top", "bottom" */
    const char *json;          /* the whole viewport, for fields this header doesn't know ("null" when none) */
    int reserved_count; const quiver_rect *reserved; /* spots the phone keeps (its menu button) */
    int items;                 /* 3.4: 1 = the phone presses "item" regions and sends their actions */
    int streams;               /* 3.4: 1 = a drag or pinch bound to an action streams PRESS, VALUEs
                                * (the centroid; the pinch's log2(scale)/8), RELEASE (TOUCH-SDK 5) */
    int groups;                /* 3.5: 1 = the phone scrolls "group" regions and streams "stream" items */
} quiver_viewport;
/* The phone's viewport: on connect if a touch client is streaming, on every rotation or
 * hand change, and with orientation "" when it leaves. Valid during the call only. */
typedef void (*quiver_on_viewport)(void *user, const quiver_viewport *v);
void quiver_on_viewport_cb(quiver_mod *m, quiver_on_viewport cb, void *user);

/* Replace the whole layout (TOUCH-SDK section 3: a JSON object, at most 64 KB less 64 bytes).
 * Copied; the SDK thread sends the latest one, and again after a reconnect. Quiver checks
 * it and logs why it refuses one (`quiver touch status` shows it too). Returns 1 when kept
 * for sending, 0 if it isn't one JSON object or is too big (nothing changes). */
int quiver_touch_layout(quiver_mod *m, const char *json);
/* Which named contexts are active now ("map", "explore", "artifact", "menu"),
 * comma-separated; "" or NULL = "default". Small and frequent: call it whenever the game's
 * state changes (latest wins). Returns 1, or 0 for a bad name ([a-z0-9_.-], at most 48
 * bytes) or more than 16 of them. */
int quiver_touch_context(quiver_mod *m, const char *names);
/* 3.3 (TOUCH-SDK section 9.2): where the game draws UI now, so the phone keeps its on-scene
 * controls off it and sends touches inside a panel or menu to the game. `json` is one object,
 * at most 16 KB (4 KB before 3.4):
 *     {"regions":[{"kind":"subtitle","x":0.1,"y":0.82,"w":0.8,"h":0.12}]}
 * x, y, w, h in fractions of the video (0..1, from the top left); kind "subtitle", "panel",
 * "menu", "prompt", "hud", "item" or another [a-z0-9_.-] name; at most 32 regions besides
 * items. NULL, "" or no regions = none. Call it whenever they change (latest wins; Quiver takes
 * up to 30 a second); the SDK sends the latest, and again after a reconnect. Quiver checks the
 * rest and logs why it refuses one (`quiver touch status` too). Returns 1 when kept for
 * sending, 0 if it isn't one JSON object with a "regions" array or is too big (nothing changes).
 *
 * 3.4 (TOUCH-SDK section 9.6): items, the touch targets of UI you draw yourself (a dialogue's
 * choices, a menu's entries), at most 32 more:
 *     {"kind":"item","x":0.1,"y":0.75,"w":0.8,"h":0.1,"id":"dlg.c17.2",
 *      "action":"dlg.choose","value":2,"enabled":true,"radius":0.02}
 * `id` (required, [a-z0-9_.-] at most 48 bytes, unique among the items and groups);
 * `action` (absent: the id), `value` (an int16, absent 0) and `enabled` (absent true) say
 * what a tap sends; `radius` is the card's corner radius in fractions of the video's height
 * (0..0.5, absent: the phone's). When the viewport says `items` (quiver_viewport.items), the
 * phone draws a press on an enabled item and, on a lift inside it, calls your
 * quiver_on_touch_action with the action, PRESS then RELEASE, `value` / 32767 (times 32767,
 * rounded, is the item's value again), and x, y at the item's centre. A lift outside, a
 * scroll, a cancelled touch: nothing. Without `items` (an older phone or Quiver) the phone
 * treats items like "hud" regions: draw your own fallback.
 *
 * 3.5 (section 9.6): scroll groups and sliders, when the viewport says `groups`
 * (quiver_viewport.groups). At most 4 groups, counted among the 32 regions:
 *     {"kind":"group","x":0.05,"y":0.3,"w":0.9,"h":0.6,"id":"dlg.list","axis":"y","moving":false}
 * `id` (required, unique among the items and groups), `axis` "y" (absent) or "x", `moving`
 * (absent false: say true while your momentum or rubber band runs). An item's `group` names a
 * group in the same message (else the message is refused): it is hit only inside the group's
 * rect, and a drag past ~10 pt along the axis cancels its press and streams to the group's id
 * (PRESS, VALUEs, RELEASE at the touch point, as section 5's gesture streams). You own the
 * offset, rubber band and momentum: send the items again each frame while it scrolls, ids
 * stable per row (a press in progress survives). An item's `stream` (absent false) makes a
 * drag on it (across its group's axis, if in one) stream to its action at the touch point,
 * and its tap PRESS and RELEASE at the touch point rather than the centre; `steps` (2..101,
 * only with `stream`) are haptic ticks along its long side. */
int quiver_touch_ui(quiver_mod *m, const char *json);

typedef enum quiver_touch_phase { QUIVER_TOUCH_PRESS = 1, QUIVER_TOUCH_RELEASE = 2, QUIVER_TOUCH_VALUE = 3 } quiver_touch_phase;
/* A widget or gesture bound to { "action": id } (TOUCH-SDK section 5), or a tap on one of
 * your items (3.4, the item's action). `value` in -1..1 (a scroll strip, an item's
 * value / 32767), x, y in 0..1 of the video, < 0 = no point. A stick on an action (TOUCH-SDK
 * section 5): PRESS as the thumb lands, a VALUE per move, RELEASE as it lifts; `value` its
 * magnitude 0..1, and the stick is 2*x - 1, 2*y - 1 (right and down positive: up < 0). */
typedef void (*quiver_on_touch_action)(void *user, const char *action_id, quiver_touch_phase phase,
                                       float value, float x, float y);
void quiver_on_touch_action_cb(quiver_mod *m, quiver_on_touch_action cb, void *user);

/* ---- Metrics (SIGHT-HUD) ----------------------------------------------------------- */

typedef int32_t quiver_metric; /* small index; < 0 = invalid */
#define QUIVER_NO_METRIC (-1)

typedef enum quiver_kind {
    QUIVER_GAUGE = 1, /* a number, latest wins (fps, ms, %) */
    QUIVER_COUNTER,   /* monotonic count; Quiver shows a rate */
    QUIVER_SERIES,    /* per-event samples (quiver_sample): through the shared-memory ring */
    QUIVER_FRAME,     /* per-frame records (quiver_frame_submit): through the ring */
    QUIVER_STATE,     /* one of the descriptor's declared values ("on", "off") */
    QUIVER_TEXT,      /* short text ("DLSS K", "1280x800") */
    QUIVER_EVENT      /* marks on a timeline (quiver_mark) */
} quiver_kind;

/* Declare (or look up) a metric. `name` is relative to the surface: "fg.state" becomes
 * "aco-dlss.fg.state" (at most 64 bytes in all). `descriptor_json` may be NULL when
 * quiver-options.toml declares [metric.<name>]; otherwise a JSON object with the other
 * descriptor fields (quiver_perf::descriptor::MetricDescriptor: unit, label, short, help,
 * values, roles, thresholds...; not id, name or kind). A state metric needs its `values`.
 * Call at init, not per frame. Up to 64. Returns QUIVER_NO_METRIC on the no-op handle or
 * a bad name; Quiver's verdict comes later (quiver_metric_status). */
quiver_metric quiver_metric_declare(quiver_mod *m, const char *name, quiver_kind kind, const char *descriptor_json);
/* 1 accepted by Quiver, 0 not yet answered, -1 refused (or invalid). */
int quiver_metric_status(const quiver_mod *m, quiver_metric h);

/* Low-rate values: coalesced (latest wins) and sent at most 10 times a second. No locks,
 * no syscalls, no allocation. */
void quiver_gauge(quiver_mod *m, quiver_metric h, double value);
void quiver_count(quiver_mod *m, quiver_metric h, uint64_t delta);
void quiver_state(quiver_mod *m, quiver_metric h, const char *value); /* a declared value */
void quiver_text(quiver_mod *m, quiver_metric h, const char *utf8);   /* <= 160 bytes, copied; the HUD shows 48 */
/* A mark on an event metric (FG reset, teleport, benchmark begin). Times are QPC ticks
 * (quiver_now()); dur_qpc 0 = none. `label` may be NULL (<= 48 bytes). */
void quiver_mark(quiver_mod *m, quiver_metric h, int64_t t_qpc, int64_t dur_qpc, const char *label);
int64_t quiver_now(void); /* QueryPerformanceCounter */

/* Per-frame data (3.1; Quiver's design/SIGHT-HUD.md sections 3.8 and 3.18). Under a Quiver
 * that offers rings (the `rings` capability), the SDK thread asks for one once a frame or
 * series metric is accepted, and maps it (CreateFileW + MapViewOfFile on the file Quiver
 * made in the session's shared-memory dir; layout: quiver-perf's include/quiver_perf.h).
 * From then on quiver_frame_submit and quiver_sample write one 128-byte record each, lock-
 * and syscall-free; before that (or under an older Quiver, which refuses frame and series
 * metrics) they drop the record and count it in quiver_stats.dropped.
 *
 * Frame generation: give every present you make a record with its flags, and Quiver counts
 * rendered (REAL, or REAL|NOFG) and generated (GENERATED) frames per second from them. They
 * drive the HUD's base FPS ("79 -> 158") and FG multiplier while Quiver's own counting (the
 * Sight layer's, from Reflex) has nothing, marked as your mod's. A frame metric that claims
 * no roles is read by these flags; one claiming "frame.base"/"frame.generated" (with flag
 * filters) by its claims. Without a ring, gauges claiming the roles "fps.base",
 * "fps.generated" and "fg.ratio" do the same at 10 Hz. */
enum {
    QUIVER_FRAME_REAL = 1u << 0,      /* rendered by the game */
    QUIVER_FRAME_GENERATED = 1u << 1, /* generated (interpolated/extrapolated) */
    QUIVER_FRAME_NOFG = 1u << 2       /* FG off: real and the only present */
};
typedef struct quiver_frame {
    uint64_t key;       /* your present sequence on this swapchain (1, 2, 3...) */
    uint32_t flags;     /* QUIVER_FRAME_* */
    uint32_t swapchain; /* any id; change it when the swapchain is recreated/resized */
    int64_t t;          /* the record's time (e.g. your Present call) */
    int nfields;        /* <= 12, in the order the descriptor's `fields` lists them */
    int64_t f[12];      /* timestamps (QPC) or integers; 0 = absent */
} quiver_frame;
void quiver_frame_submit(quiver_mod *m, quiver_metric h, const quiver_frame *fr);
void quiver_sample(quiver_mod *m, quiver_metric h, int64_t t_qpc, double value);
/* 1 while the ring is mapped and Quiver reads it (it then wants your records); 0 before,
 * without a ring, or under a Quiver older than 3.1. One load. */
int quiver_perf_wanted(const quiver_mod *m);

/* ---- Diagnostics ------------------------------------------------------------------- */

typedef struct quiver_stats {
    unsigned long connects; /* pipe connections made */
    unsigned long sent;     /* messages written */
    unsigned long received; /* messages read */
    unsigned long dropped;  /* values, marks or messages dropped (full, slow, refused) */
} quiver_stats;
void quiver_get_stats(const quiver_mod *m, quiver_stats *out);

#ifdef __cplusplus
}
#endif
#endif /* QUIVER_MOD_H */

/* ===================================================================================== */
#ifdef QUIVER_MOD_IMPLEMENTATION
#ifndef QUIVER_MOD_IMPLEMENTED
#define QUIVER_MOD_IMPLEMENTED

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#define QV_UNDEF_LEAN
#endif
#include <windows.h>
#ifdef QV_UNDEF_LEAN
#undef WIN32_LEAN_AND_MEAN
#undef QV_UNDEF_LEAN
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define QV_MAX_METRICS 64
#define QV_MAX_OPTIONS 128
#define QV_MAX_VALUES 256
#define QV_STEREO_CODE 32
#define QV_STEREO_TEXT 800  /* 200 characters */
#define QV_ID 64           /* option ids and metric names */
#define QV_TEXT 160        /* text values */
#define QV_WORD 48         /* state values, mark labels */
#define QV_MAX_FRAME 65536 /* what we send */
#define QV_MAX_RX 262144   /* what we accept */
#define QV_OUTQ 65536      /* queued control messages (changed, log, ack) */
#define QV_INQ 262144      /* QUIVER_POLL: received messages waiting for quiver_poll */
#define QV_MARKS 64
#define QV_REJ 4096
#define QV_READ 16384
#define QV_TOUCH_MAX (QV_MAX_FRAME - 64) /* a layout's JSON, so its message fits a frame */
#define QV_TOUCH_CTX 1024                 /* the contexts as a JSON array */
#define QV_TOUCH_UI 16384                 /* the UI regions' JSON (3.3; 16 KB from 3.4) */
#define QV_VP_REGIONS 8
#define QV_UNSENT (-1)
#define QV_REFUSED (-2)
#define QV_SENT (-3)

typedef struct qv_slot {
    char name[QV_ID + 1];
    int kind;
    char *desc;            /* inner members of the descriptor object, or NULL */
    volatile LONG remote;  /* Quiver's index; QV_UNSENT, QV_SENT (no answer yet), QV_REFUSED */
    volatile LONG dirty;   /* has a value Quiver hasn't got */
    volatile LONG has;     /* ever had a value (resent on reconnect) */
    volatile LONG lock;    /* try-lock for text */
    volatile LONG64 bits;  /* gauge: double bits; counter: total */
    char text[QV_TEXT + 1];
} qv_slot;

typedef struct qv_mark {
    volatile LONG state; /* 0 free, 1 being written, 2 ready */
    LONG slot;
    int64_t at, dur;
    int has_label;
    char label[QV_WORD + 1];
} qv_mark;

typedef struct qv_kv {
    char id[QV_ID + 1];
    char *text;
} qv_kv;

typedef struct qv_buf {
    char *p;
    size_t len, cap, max;
    int over;
} qv_buf;

/* The ring (quiver-perf's qv_ring_header / qv_record, little-endian x86). */
#define QV_RING_MAGIC 0x474E495256515551ull /* "QUQVRING" */
#define QV_RING_HDR 4096
#define QV_RING_SLOT 128
#define QV_RING_REQ (4096 + 4096 * 128) /* 4096 slots: ~13 s of 3 records a frame at 100 fps */
#define QV_COMMIT_BUSY 0x8000000000000000ull
#define QV_OFF_RESERVE 64
#define QV_OFF_HEARTBEAT 128
#define QV_OFF_DROPPED 136

struct quiver_mod {
    int live; /* 0: the no-op handle */
    unsigned flags;
    char surface[49];
    char *schema;
    char module[128];
    WCHAR pipe[260];
    HANDLE thread, stop_ev, wake_ev, rev, wev, h;
    HMODULE self;
    CRITICAL_SECTION cs;
    volatile LONG connected;
    volatile LONG decl_dirty, opts_dirty;
    int caps_metrics, caps_options;
    int proto; /* the protocol Quiver's welcome agreed on */
    /* quiver_set_stereo_layout: -1 never said, 0 withdrawn, else 1 + QV_STEREO_* index */
    volatile LONG stereo, stereo_dirty, stereo_why; /* stereo_why: there is a reason */
    char stereo_code[QV_STEREO_CODE + 1], stereo_text[QV_STEREO_TEXT + 1]; /* under cs */
    quiver_on_values on_values;
    void *values_user;
    quiver_on_action on_action;
    void *action_user;
    qv_slot *slots;
    volatile LONG nslots;
    char (*opts)[QV_ID + 1];
    int nopts;
    qv_kv *vals;
    int nvals;
    qv_buf outq, inq;
    qv_mark *marks;
    volatile LONG mark_next;
    /* while a values callback runs */
    DWORD deliver_tid;
    qv_buf rej;
    /* the SDK thread's own */
    char *rx, *rtmp;
    size_t rx_len;
    char *wbuf;
    LARGE_INTEGER last_m, last_decl, freq;
    DWORD backoff;
    volatile LONG st_connects, st_sent, st_received, st_dropped;
    /* the ring (3.1): granted, asked for this connection, mapped (published last), its slot
     * count, game threads inside a write, Quiver reads it (perf_ctl) */
    int caps_rings, ring_asked;
    char *volatile ring;
    HANDLE ring_map;
    uint32_t ring_slots;
    volatile LONG ring_users, perf_wanted;
    LARGE_INTEGER ring_beat;
    /* touch (3.2): granted; the latest layout and contexts (under cs) and whether the SDK
     * thread still has to send them; the callbacks */
    int caps_touch;
    char *touch_layout;
    char touch_ctx[QV_TOUCH_CTX];
    volatile LONG touch_layout_dirty, touch_ctx_dirty;
    /* 3.3: the latest UI regions, the "regions" array's text (under cs), once set */
    char touch_ui[QV_TOUCH_UI + 1];
    int touch_ui_set;
    volatile LONG touch_ui_dirty;
    quiver_on_viewport on_viewport;
    void *viewport_user;
    quiver_on_touch_action on_touch_action;
    void *touch_action_user;
};

static quiver_mod qv_noop_handle; /* zeroed: not live */

/* ---- small helpers (no CRT; volatile keeps compilers from turning the loops back into
 * memcpy/strlen calls) ---- */

static size_t qv_strlen(const char *s) {
    const volatile char *v = s;
    size_t n = 0;
    if (!s) return 0;
    while (v[n]) n++;
    return n;
}

static void qv_copy(void *dst, const void *src, size_t n) {
    volatile char *d = (volatile char *)dst;
    const char *s = (const char *)src;
    while (n--) *d++ = *s++;
}

static void qv_zero(void *dst, size_t n) {
    volatile char *d = (volatile char *)dst;
    while (n--) *d++ = 0;
}

static int qv_contains(const char *hay, size_t n, const char *needle) {
    size_t k = qv_strlen(needle), i, j;
    for (i = 0; i + k <= n; i++) {
        for (j = 0; j < k && hay[i + j] == needle[j]; j++) {}
        if (j == k) return 1;
    }
    return 0;
}

static int qv_streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static void *qv_alloc(size_t n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
static void qv_free(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }

static char *qv_strdup(const char *s, size_t max) {
    size_t n = qv_strlen(s);
    char *d;
    if (n > max) n = max;
    d = (char *)qv_alloc(n + 1);
    if (d) qv_copy(d, s, n);
    return d;
}

/* Length of the longest prefix of s (at most max bytes) that ends on a UTF-8 boundary. */
static size_t qv_cut(const char *s, size_t max) {
    size_t n = qv_strlen(s);
    if (n <= max) return n;
    n = max;
    while (n > 0 && (((unsigned char)s[n]) & 0xC0) == 0x80) n--;
    return n;
}

/* [a-z0-9_.-], 1..max bytes. */
static int qv_ident(const char *s, size_t max, int dots) {
    size_t n = 0;
    if (!s || !*s) return 0;
    for (; s[n]; n++) {
        char c = s[n];
        if (n >= max) return 0;
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || (dots && c == '.') ||
              (dots == 2 && c >= 'A' && c <= 'Z')))
            return 0;
    }
    return 1;
}

static int qv_buf_init(qv_buf *b, size_t cap, size_t max) {
    b->p = (char *)qv_alloc(cap);
    b->len = 0;
    b->cap = b->p ? cap : 0;
    b->max = max;
    b->over = 0;
    return b->p != 0;
}

static void qv_buf_free(qv_buf *b) {
    qv_free(b->p);
    b->p = 0;
    b->len = b->cap = 0;
}

static void qv_put(qv_buf *b, const char *s, size_t n) {
    if (b->over) return;
    if (b->len + n > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        char *np;
        while (cap < b->len + n) cap *= 2;
        if (cap > b->max) cap = b->max;
        if (b->len + n > cap) { b->over = 1; return; }
        np = b->p ? (char *)HeapReAlloc(GetProcessHeap(), 0, b->p, cap) : (char *)qv_alloc(cap);
        if (!np) { b->over = 1; return; }
        b->p = np;
        b->cap = cap;
    }
    qv_copy(b->p + b->len, s, n);
    b->len += n;
}

static void qv_puts(qv_buf *b, const char *s) { qv_put(b, s, qv_strlen(s)); }

static void qv_put_u64(qv_buf *b, uint64_t v) {
    char t[24];
    int i = 23;
    t[i] = 0;
    do { t[--i] = (char)('0' + (int)(v % 10)); v /= 10; } while (v);
    qv_puts(b, t + i);
}

static void qv_put_i64(qv_buf *b, int64_t v) {
    if (v < 0) { qv_puts(b, "-"); qv_put_u64(b, (uint64_t)0 - (uint64_t)v); }
    else qv_put_u64(b, (uint64_t)v);
}

/* A finite double as JSON (6 significant decimals is plenty for a HUD). 0 if not finite. */
static int qv_put_double(qv_buf *b, double v) {
    uint64_t ip, fp;
    int e = 0, i;
    char frac[8];
    if (!(v == v) || v > 1.7976931348623157e308 || v < -1.7976931348623157e308) return 0;
    if (v < 0) { qv_puts(b, "-"); v = -v; }
    if (v != 0 && (v >= 1e15 || v < 1e-4)) {
        while (v >= 10) { v /= 10; e++; }
        while (v < 1) { v *= 10; e--; }
    }
    ip = (uint64_t)v;
    fp = (uint64_t)((v - (double)ip) * 1e6 + 0.5);
    if (fp >= 1000000) { ip++; fp -= 1000000; }
    if (e && ip >= 10) { ip /= 10; e++; }
    qv_put_u64(b, ip);
    if (fp) {
        for (i = 5; i >= 0; i--) { frac[i] = (char)('0' + (int)(fp % 10)); fp /= 10; }
        i = 6;
        while (i > 0 && frac[i - 1] == '0') i--;
        frac[i] = 0;
        qv_puts(b, ".");
        qv_puts(b, frac);
    }
    if (e) { qv_puts(b, "e"); qv_put_i64(b, e); }
    return 1;
}

/* A JSON string of at most `max` bytes of s, with invalid UTF-8 replaced by U+FFFD and
 * control characters escaped. */
static void qv_put_str(qv_buf *b, const char *s, size_t max) {
    static const char hexd[] = "0123456789abcdef";
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    size_t n = qv_cut((const char *)p, max), i = 0;
    qv_puts(b, "\"");
    while (i < n) {
        unsigned char c = p[i];
        size_t len = 0, k;
        if (c < 0x80) {
            if (c == '"' || c == '\\') { char e[2]; e[0] = '\\'; e[1] = (char)c; qv_put(b, e, 2); }
            else if (c < 0x20) { char e[6]; e[0] = '\\'; e[1] = 'u'; e[2] = '0'; e[3] = '0'; e[4] = hexd[c >> 4]; e[5] = hexd[c & 15]; qv_put(b, e, 6); }
            else qv_put(b, (const char *)&p[i], 1);
            i++;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) len = 2;
        else if (c >= 0xE0 && c <= 0xEF) len = 3;
        else if (c >= 0xF0 && c <= 0xF4) len = 4;
        for (k = 1; len && k < len; k++)
            if (i + k >= n || (p[i + k] & 0xC0) != 0x80) len = 0;
        /* overlong 3/4-byte forms, surrogates, > U+10FFFF */
        if (len == 3 && ((c == 0xE0 && p[i + 1] < 0xA0) || (c == 0xED && p[i + 1] >= 0xA0))) len = 0;
        if (len == 4 && ((c == 0xF0 && p[i + 1] < 0x90) || (c == 0xF4 && p[i + 1] >= 0x90))) len = 0;
        if (!len) { qv_put(b, "\xEF\xBF\xBD", 3); i++; continue; }
        qv_put(b, (const char *)&p[i], len);
        i += len;
    }
    qv_puts(b, "\"");
}

/* ---- a small JSON reader for what Quiver sends ---- */

typedef struct qv_js {
    const char *p, *end;
} qv_js;

static void qv_ws(qv_js *j) {
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}

static int qv_lit(qv_js *j, char c) {
    qv_ws(j);
    if (j->p < j->end && *j->p == c) { j->p++; return 1; }
    return 0;
}

static int qv_hex4(const char *p, unsigned *out) {
    int i;
    unsigned v = 0;
    for (i = 0; i < 4; i++) {
        char c = p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = v;
    return 1;
}

/* Parse a string; write at most cap-1 bytes (cut on a character) plus a NUL into out
 * (out may be NULL to skip). Returns 0 on malformed input. */
static int qv_str(qv_js *j, char *out, size_t cap) {
    size_t n = 0;
    qv_ws(j);
    if (j->p >= j->end || *j->p != '"') return 0;
    j->p++;
    while (j->p < j->end && *j->p != '"') {
        char u[4];
        size_t ul = 1;
        unsigned cp;
        if (*j->p == '\\') {
            if (j->end - j->p < 2) return 0;
            j->p++;
            switch (*j->p) {
            case '"': u[0] = '"'; break;
            case '\\': u[0] = '\\'; break;
            case '/': u[0] = '/'; break;
            case 'b': u[0] = '\b'; break;
            case 'f': u[0] = '\f'; break;
            case 'n': u[0] = '\n'; break;
            case 'r': u[0] = '\r'; break;
            case 't': u[0] = '\t'; break;
            case 'u':
                if (j->end - j->p < 5 || !qv_hex4(j->p + 1, &cp)) return 0;
                j->p += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    unsigned lo;
                    if (j->end - j->p < 7 || j->p[1] != '\\' || j->p[2] != 'u' || !qv_hex4(j->p + 3, &lo) || lo < 0xDC00 || lo > 0xDFFF) {
                        cp = 0xFFFD;
                    } else {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        j->p += 6;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD;
                }
                if (cp < 0x80) { u[0] = (char)cp; }
                else if (cp < 0x800) { u[0] = (char)(0xC0 | (cp >> 6)); u[1] = (char)(0x80 | (cp & 0x3F)); ul = 2; }
                else if (cp < 0x10000) { u[0] = (char)(0xE0 | (cp >> 12)); u[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); u[2] = (char)(0x80 | (cp & 0x3F)); ul = 3; }
                else { u[0] = (char)(0xF0 | (cp >> 18)); u[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); u[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); u[3] = (char)(0x80 | (cp & 0x3F)); ul = 4; }
                break;
            default: return 0;
            }
            j->p++;
        } else {
            u[0] = *j->p++;
        }
        if (out && n + ul < cap) { qv_copy(out + n, u, ul); n += ul; }
        else if (out) { cap = n + 1; } /* full: stop writing (keeps a whole character) */
    }
    if (j->p >= j->end) return 0;
    j->p++;
    if (out && cap) out[n] = 0;
    return 1;
}

static int qv_skip(qv_js *j, int depth) {
    qv_ws(j);
    if (j->p >= j->end || depth > 64) return 0;
    switch (*j->p) {
    case '"': return qv_str(j, 0, 0);
    case '{':
    case '[': {
        char close = *j->p == '{' ? '}' : ']';
        int obj = close == '}';
        j->p++;
        if (qv_lit(j, close)) return 1;
        for (;;) {
            if (obj && (!qv_str(j, 0, 0) || !qv_lit(j, ':'))) return 0;
            if (!qv_skip(j, depth + 1)) return 0;
            if (qv_lit(j, ',')) continue;
            return qv_lit(j, close);
        }
    }
    default:
        if (*j->p != '-' && *j->p != 't' && *j->p != 'f' && *j->p != 'n' && (*j->p < '0' || *j->p > '9')) return 0;
        while (j->p < j->end && *j->p != ',' && *j->p != '}' && *j->p != ']' && *j->p != ' ' && *j->p != '\n' && *j->p != '\r' && *j->p != '\t') j->p++;
        return 1;
    }
}

static int qv_int(qv_js *j, int64_t *out) {
    int64_t v = 0;
    int neg = 0, any = 0;
    qv_ws(j);
    if (j->p < j->end && *j->p == '-') { neg = 1; j->p++; }
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        if (v < 922337203685477580LL) v = v * 10 + (*j->p - '0');
        j->p++;
        any = 1;
    }
    if (!any) return 0;
    /* tolerate a fraction or exponent: skip it */
    while (j->p < j->end && (*j->p == '.' || *j->p == 'e' || *j->p == 'E' || *j->p == '+' || *j->p == '-' || (*j->p >= '0' && *j->p <= '9'))) j->p++;
    *out = neg ? -v : v;
    return 1;
}

/* Object iteration: after qv_obj_begin, each qv_obj_next reads a key and leaves j at its
 * value (which the caller must consume). Returns 1 for a member, 0 at the end, -1 bad. */
static int qv_obj_begin(qv_js *j) { return qv_lit(j, '{'); }

static int qv_obj_next(qv_js *j, int *first, char *key, size_t cap) {
    if (qv_lit(j, '}')) return 0;
    if (!*first && !qv_lit(j, ',')) return -1;
    *first = 0;
    if (!qv_str(j, key, cap) || !qv_lit(j, ':')) return -1;
    return 1;
}

/* ---- queues ---- */

static void qv_queue(quiver_mod *m, qv_buf *q, const char *body, size_t n) {
    char len[4];
    EnterCriticalSection(&m->cs);
    if (q->len + 4 + n > q->max) {
        InterlockedIncrement(&m->st_dropped);
    } else {
        len[0] = (char)(n & 0xFF); len[1] = (char)((n >> 8) & 0xFF); len[2] = (char)((n >> 16) & 0xFF); len[3] = (char)((n >> 24) & 0xFF);
        q->over = 0;
        qv_put(q, len, 4);
        qv_put(q, body, n);
        if (q->over) { q->over = 0; InterlockedIncrement(&m->st_dropped); }
    }
    LeaveCriticalSection(&m->cs);
}

/* Move a queue's contents out (the caller frees them). */
static char *qv_take(quiver_mod *m, qv_buf *q, size_t *len) {
    char *out = 0;
    EnterCriticalSection(&m->cs);
    if (q->len) {
        out = (char *)qv_alloc(q->len);
        if (out) { qv_copy(out, q->p, q->len); *len = q->len; }
        q->len = 0;
    }
    LeaveCriticalSection(&m->cs);
    return out;
}

static void qv_control(quiver_mod *m, qv_buf *b) {
    if (!b->over && b->len) {
        qv_queue(m, &m->outq, b->p, b->len);
        SetEvent(m->wake_ev);
    } else if (b->over) {
        InterlockedIncrement(&m->st_dropped);
    }
}

/* ---- the values cache ---- */

static void qv_cache_set(quiver_mod *m, const char *id, const char *text) {
    int i;
    char *t = qv_strdup(text, 4096);
    if (!t) return;
    EnterCriticalSection(&m->cs);
    for (i = 0; i < m->nvals; i++) {
        if (qv_streq(m->vals[i].id, id)) {
            qv_free(m->vals[i].text);
            m->vals[i].text = t;
            t = 0;
            break;
        }
    }
    if (t && m->nvals < QV_MAX_VALUES) {
        qv_copy(m->vals[m->nvals].id, id, qv_cut(id, QV_ID));
        m->vals[m->nvals].text = t;
        m->nvals++;
        t = 0;
    }
    LeaveCriticalSection(&m->cs);
    qv_free(t);
}

/* ---- the SDK thread ---- */

static int qv_write(quiver_mod *m, const char *body, size_t n) {
    OVERLAPPED ov;
    DWORD done = 0;
    BOOL ok;
    if (n > QV_MAX_FRAME) { InterlockedIncrement(&m->st_dropped); return 1; }
    m->wbuf[0] = (char)(n & 0xFF); m->wbuf[1] = (char)((n >> 8) & 0xFF); m->wbuf[2] = (char)((n >> 16) & 0xFF); m->wbuf[3] = (char)((n >> 24) & 0xFF);
    qv_copy(m->wbuf + 4, body, n);
    qv_zero(&ov, sizeof ov);
    ov.hEvent = m->wev;
    ResetEvent(m->wev);
    ok = WriteFile(m->h, m->wbuf, (DWORD)(n + 4), &done, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) {
        /* Backpressure: Quiver isn't reading. Don't queue behind it; reconnect later. */
        if (WaitForSingleObject(m->wev, 500) != WAIT_OBJECT_0) {
            CancelIo(m->h);
            GetOverlappedResult(m->h, &ov, &done, TRUE);
            return 0;
        }
        ok = GetOverlappedResult(m->h, &ov, &done, FALSE);
    }
    if (!ok || done != n + 4) return 0;
    InterlockedIncrement(&m->st_sent);
    return 1;
}

static int qv_send(quiver_mod *m, qv_buf *b) {
    if (b->over) { InterlockedIncrement(&m->st_dropped); return 1; }
    return qv_write(m, b->p, b->len);
}

static void qv_hello(quiver_mod *m, qv_buf *b) {
    b->len = 0;
    b->over = 0;
    qv_puts(b, "{\"t\":\"hello\",\"proto\":3,\"sdk\":\"" QUIVER_MOD_SDK "\",\"mod\":");
    qv_put_str(b, m->surface, 48);
    qv_puts(b, ",\"pid\":");
    qv_put_u64(b, GetCurrentProcessId());
    if (m->module[0]) { qv_puts(b, ",\"module\":"); qv_put_str(b, m->module, 127); }
#ifdef QUIVER_MOD_VERSION
    qv_puts(b, ",\"version\":");
    qv_put_str(b, QUIVER_MOD_VERSION, 32);
#endif
    if (m->schema) { qv_puts(b, ",\"schema\":"); qv_put_str(b, m->schema, QV_MAX_FRAME / 2); }
    qv_puts(b, ",\"caps\":[\"options\",\"metrics\",\"actions\",\"log\",\"rings\",\"touch\"]}");
}

/* Deliver a values object (`welcome`/`set`) to the callback; returns the ack's rejected
 * members in m->rej. `seq` < 0: no ack. */
static void qv_deliver_values(quiver_mod *m, const char *vstart, const char *vend, int64_t seq, int callback) {
    qv_js j;
    int first = 1, count = 0, r, i, cap;
    size_t arena_len = (size_t)(vend - vstart) * 3 + 64;
    char *arena, *ap;
    quiver_value *vals;
    char key[QV_ID + 1];
    quiver_on_values cb;
    void *user;
    qv_buf ack;

    cap = 256;
    arena = (char *)qv_alloc(arena_len + sizeof(quiver_value) * (size_t)cap);
    if (!arena) return;
    vals = (quiver_value *)arena;
    ap = arena + sizeof(quiver_value) * (size_t)cap;
    j.p = vstart;
    j.end = vend;
    if (!qv_obj_begin(&j)) { qv_free(arena); return; }
    while ((r = qv_obj_next(&j, &first, key, sizeof key)) == 1) {
        int f2 = 1, r2;
        char k2[8];
        char *id = ap, *text = 0, *json = 0;
        size_t kl = qv_strlen(key);
        qv_copy(ap, key, kl + 1);
        ap += kl + 1;
        if (!qv_obj_begin(&j)) { r = -1; break; }
        while ((r2 = qv_obj_next(&j, &f2, k2, sizeof k2)) == 1) {
            if (qv_streq(k2, "text")) {
                text = ap;
                if (!qv_str(&j, ap, (size_t)(arena + arena_len + sizeof(quiver_value) * (size_t)cap - ap))) { r2 = -1; break; }
                ap += qv_strlen(ap) + 1;
            } else if (qv_streq(k2, "json")) {
                const char *s;
                qv_ws(&j);
                s = j.p;
                if (!qv_skip(&j, 1)) { r2 = -1; break; }
                json = ap;
                qv_copy(ap, s, (size_t)(j.p - s));
                ap += j.p - s;
                *ap++ = 0;
            } else if (!qv_skip(&j, 1)) {
                r2 = -1;
                break;
            }
        }
        if (r2 < 0) { r = -1; break; }
        if (!text || !qv_ident(id, QV_ID, 2)) continue;
        qv_cache_set(m, id, text);
        if (count < cap) {
            vals[count].id = id;
            vals[count].text = text;
            vals[count].json = json ? json : "null";
            count++;
        }
    }
    EnterCriticalSection(&m->cs);
    cb = m->on_values;
    user = m->values_user;
    LeaveCriticalSection(&m->cs);
    m->rej.len = 0;
    m->rej.over = 0;
    if (r == 0 && callback && cb && count) {
        m->deliver_tid = GetCurrentThreadId();
        if (cb(user, vals, count) != 0) {
            for (i = 0; i < count; i++) quiver_reject(m, vals[i].id, "rejected by the mod");
        }
        m->deliver_tid = 0;
    }
    if (seq >= 0 && qv_buf_init(&ack, 256, QV_MAX_FRAME)) {
        qv_puts(&ack, "{\"t\":\"ack\",\"seq\":");
        qv_put_i64(&ack, seq);
        if (m->rej.len) { qv_puts(&ack, ",\"rejected\":{"); qv_put(&ack, m->rej.p, m->rej.len); qv_puts(&ack, "}"); }
        qv_puts(&ack, "}");
        qv_control(m, &ack);
        qv_buf_free(&ack);
    }
    m->rej.len = 0;
    qv_free(arena);
}

/* Find a member's value span in a top-level object. */
static int qv_member(const char *body, size_t n, const char *name, const char **vs, const char **ve) {
    qv_js j;
    int first = 1, r;
    char key[16];
    j.p = body;
    j.end = body + n;
    if (!qv_obj_begin(&j)) return 0;
    while ((r = qv_obj_next(&j, &first, key, sizeof key)) == 1) {
        qv_ws(&j);
        *vs = j.p;
        if (!qv_skip(&j, 1)) return 0;
        *ve = j.p;
        if (qv_streq(key, name)) return 1;
    }
    return 0;
}

static int qv_member_str(const char *body, size_t n, const char *name, char *out, size_t cap) {
    const char *vs, *ve;
    qv_js j;
    if (!qv_member(body, n, name, &vs, &ve)) return 0;
    j.p = vs;
    j.end = ve;
    return qv_str(&j, out, cap);
}

static int qv_member_int(const char *body, size_t n, const char *name, int64_t *out) {
    const char *vs, *ve;
    qv_js j;
    if (!qv_member(body, n, name, &vs, &ve)) return 0;
    j.p = vs;
    j.end = ve;
    return qv_int(&j, out);
}

static int qv_has_cap(const char *body, size_t n, const char *cap) {
    const char *vs, *ve;
    qv_js j;
    char c[16];
    if (!qv_member(body, n, "caps", &vs, &ve)) return 0;
    j.p = vs;
    j.end = ve;
    if (!qv_lit(&j, '[')) return 0;
    if (qv_lit(&j, ']')) return 0;
    do {
        if (!qv_str(&j, c, sizeof c)) return 0;
        if (qv_streq(c, cap)) return 1;
    } while (qv_lit(&j, ','));
    return 0;
}

/* `id` is slot i's full id, "<surface>.<name>". */
static int qv_is_slot(const quiver_mod *m, int i, const char *id) {
    const char *a = m->surface;
    while (*a && *a == *id) { a++; id++; }
    return !*a && *id == '.' && qv_streq(m->slots[i].name, id + 1);
}

static void qv_metrics_ok(quiver_mod *m, const char *body, size_t n) {
    const char *vs, *ve;
    qv_js j;
    int first, r, i, nslots = (int)m->nslots;
    char name[QV_ID + 1];
    int64_t idx;
    if (qv_member(body, n, "ids", &vs, &ve)) {
        j.p = vs; j.end = ve; first = 1;
        if (qv_obj_begin(&j))
            while ((r = qv_obj_next(&j, &first, name, sizeof name)) == 1) {
                if (!qv_int(&j, &idx)) break;
                for (i = 0; i < nslots; i++)
                    if (qv_is_slot(m, i, name) && idx >= 0 && idx < 0xFFFF) InterlockedExchange(&m->slots[i].remote, (LONG)idx);
            }
    }
    if (qv_member(body, n, "rejected", &vs, &ve)) {
        char why[256];
        j.p = vs; j.end = ve; first = 1;
        if (qv_obj_begin(&j))
            while ((r = qv_obj_next(&j, &first, name, sizeof name)) == 1) {
                int retry;
                if (!qv_str(&j, why, sizeof why)) break;
                /* "too many declarations; retry in a second": send it again later */
                retry = qv_contains(why, qv_strlen(why), "retry");
                for (i = 0; i < nslots; i++)
                    if (qv_is_slot(m, i, name)) InterlockedExchange(&m->slots[i].remote, retry ? QV_UNSENT : QV_REFUSED);
                if (retry) InterlockedExchange(&m->decl_dirty, 1);
            }
    }
}

static void qv_action(quiver_mod *m, const char *body, size_t n) {
    char id[QV_ID + 1], arg[1024];
    int has_arg;
    quiver_on_action cb;
    void *user;
    if (!qv_member_str(body, n, "id", id, sizeof id)) return;
    has_arg = qv_member_str(body, n, "arg", arg, sizeof arg);
    EnterCriticalSection(&m->cs);
    cb = m->on_action;
    user = m->action_user;
    LeaveCriticalSection(&m->cs);
    if (cb) cb(user, id, has_arg ? arg : 0);
}

/* ---- touch (3.2) ---- */

/* A JSON number (no CRT: digits, a fraction, an exponent). */
static int qv_num(qv_js *j, double *out) {
    double v = 0, scale = 1;
    int neg = 0, any = 0, e = 0, eneg = 0;
    qv_ws(j);
    if (j->p < j->end && *j->p == '-') { neg = 1; j->p++; }
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') { v = v * 10 + (*j->p++ - '0'); any = 1; }
    if (j->p < j->end && *j->p == '.') {
        j->p++;
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') { scale /= 10; v += (*j->p++ - '0') * scale; any = 1; }
    }
    if (!any) return 0;
    if (j->p < j->end && (*j->p == 'e' || *j->p == 'E')) {
        j->p++;
        if (j->p < j->end && (*j->p == '+' || *j->p == '-')) { eneg = *j->p == '-'; j->p++; }
        while (j->p < j->end && *j->p >= '0' && *j->p <= '9') { if (e < 400) e = e * 10 + (*j->p - '0'); j->p++; }
        while (e-- > 0) v = eneg ? v / 10 : v * 10;
    }
    *out = neg ? -v : v;
    return 1;
}

/* A number member of a top-level object span, as a float (0 if absent). */
static float qv_member_float(const char *body, size_t n, const char *name, float dflt) {
    const char *vs, *ve;
    qv_js j;
    double d;
    if (!qv_member(body, n, name, &vs, &ve)) return dflt;
    j.p = vs;
    j.end = ve;
    return qv_num(&j, &d) ? (float)d : dflt;
}

/* An object {x, y, w, h[, name]} at j: into r (and name). Returns 0 if malformed. */
static int qv_rect_obj(qv_js *j, quiver_rect *r, char *name, size_t cap) {
    int first = 1, k;
    char key[16];
    double d;
    r->x = r->y = r->w = r->h = 0;
    if (name && cap) name[0] = 0;
    if (!qv_obj_begin(j)) return 0;
    while ((k = qv_obj_next(j, &first, key, sizeof key)) == 1) {
        if (name && qv_streq(key, "name")) { if (!qv_str(j, name, cap)) return 0; continue; }
        if (qv_streq(key, "x") || qv_streq(key, "y") || qv_streq(key, "w") || qv_streq(key, "h")) {
            if (!qv_num(j, &d)) return 0;
            if (key[0] == 'x') r->x = (float)d;
            else if (key[0] == 'y') r->y = (float)d;
            else if (key[0] == 'w') r->w = (float)d;
            else r->h = (float)d;
            continue;
        }
        if (!qv_skip(j, 1)) return 0;
    }
    return k == 0;
}

static void qv_rect_member(const char *body, size_t n, const char *name, quiver_rect *r) {
    const char *vs, *ve;
    qv_js j;
    r->x = r->y = r->w = r->h = 0;
    if (!qv_member(body, n, name, &vs, &ve)) return;
    j.p = vs;
    j.end = ve;
    qv_rect_obj(&j, r, 0, 0);
}

/* An array of rects (with names when `names` is given), at most QV_VP_REGIONS. */
static int qv_rect_list(const char *body, size_t n, const char *name, quiver_rect *out, char (*names)[16]) {
    const char *vs, *ve;
    qv_js j;
    int count = 0;
    if (!qv_member(body, n, name, &vs, &ve)) return 0;
    j.p = vs;
    j.end = ve;
    if (!qv_lit(&j, '[') || qv_lit(&j, ']')) return 0;
    do {
        quiver_rect r;
        char nm[16];
        if (!qv_rect_obj(&j, &r, nm, sizeof nm)) break;
        if (count < QV_VP_REGIONS) {
            out[count] = r;
            if (names) qv_copy(names[count], nm, sizeof nm);
            count++;
        }
    } while (qv_lit(&j, ','));
    return count;
}

static void qv_viewport(quiver_mod *m, const char *body, size_t n) {
    const char *vs, *ve;
    char orientation[24], hand[8], free_names[QV_VP_REGIONS][16], *json;
    const char *name_ptrs[QV_VP_REGIONS];
    quiver_rect free_r[QV_VP_REGIONS], reserved[QV_VP_REGIONS], sz;
    quiver_viewport v;
    quiver_on_viewport cb;
    void *user;
    int i;
    size_t vn;
    EnterCriticalSection(&m->cs);
    cb = m->on_viewport;
    user = m->viewport_user;
    LeaveCriticalSection(&m->cs);
    if (!cb || !qv_member(body, n, "viewport", &vs, &ve)) return;
    vn = (size_t)(ve - vs);
    json = (char *)qv_alloc(vn + 1);
    if (!json) return;
    qv_copy(json, vs, vn);
    qv_zero(&v, sizeof v);
    orientation[0] = 0;
    hand[0] = 0;
    v.json = json;
    if (vn && *vs == '{') {
        qv_member_str(vs, vn, "orientation", orientation, sizeof orientation);
        if (!qv_member_str(vs, vn, "hand", hand, sizeof hand)) qv_copy(hand, "both", 5);
        {
            const char *ss, *se;
            if (qv_member(vs, vn, "screen", &ss, &se)) {
                qv_js j;
                j.p = ss;
                j.end = se;
                qv_rect_obj(&j, &sz, 0, 0);
                v.screen_w = sz.w;
                v.screen_h = sz.h;
            }
        }
        v.scale = qv_member_float(vs, vn, "scale", 1.0f);
        qv_rect_member(vs, vn, "safe", &v.safe);
        qv_rect_member(vs, vn, "video", &v.video);
        v.free_count = qv_rect_list(vs, vn, "free", free_r, free_names);
        for (i = 0; i < v.free_count; i++) name_ptrs[i] = free_names[i];
        v.free_names = name_ptrs;
        v.free = free_r;
        v.reserved_count = qv_rect_list(vs, vn, "reserved", reserved, 0);
        v.reserved = reserved;
        {
            const char *is, *ie;
            v.items = qv_member(vs, vn, "items", &is, &ie) && ie - is >= 4 && is[0] == 't' && is[1] == 'r' && is[2] == 'u' && is[3] == 'e';
            v.streams = qv_member(vs, vn, "streams", &is, &ie) && ie - is >= 4 && is[0] == 't' && is[1] == 'r' && is[2] == 'u' && is[3] == 'e';
            v.groups = qv_member(vs, vn, "groups", &is, &ie) && ie - is >= 4 && is[0] == 't' && is[1] == 'r' && is[2] == 'u' && is[3] == 'e';
        }
    } else {
        hand[0] = 0;
    }
    v.orientation = orientation;
    v.hand = hand;
    cb(user, &v);
    qv_free(json);
}

static void qv_touch_action(quiver_mod *m, const char *body, size_t n) {
    char id[QV_ID + 1], phase[12];
    quiver_on_touch_action cb;
    void *user;
    quiver_touch_phase p = QUIVER_TOUCH_PRESS;
    if (!qv_member_str(body, n, "id", id, sizeof id)) return;
    if (qv_member_str(body, n, "phase", phase, sizeof phase)) {
        if (qv_streq(phase, "release")) p = QUIVER_TOUCH_RELEASE;
        else if (qv_streq(phase, "value")) p = QUIVER_TOUCH_VALUE;
    }
    EnterCriticalSection(&m->cs);
    cb = m->on_touch_action;
    user = m->touch_action_user;
    LeaveCriticalSection(&m->cs);
    if (cb) cb(user, id, p, qv_member_float(body, n, "value", 0), qv_member_float(body, n, "x", -1), qv_member_float(body, n, "y", -1));
}

/* The SDK thread: the latest layout and contexts, once each (protocol 3.2's `touch`). */
static int qv_touch_flush(quiver_mod *m, qv_buf *b) {
    if (!m->caps_touch) return 1;
    if (m->touch_layout_dirty && InterlockedExchange(&m->touch_layout_dirty, 0)) {
        b->len = 0; b->over = 0;
        qv_puts(b, "{\"t\":\"touch_layout\",\"layout\":");
        EnterCriticalSection(&m->cs);
        if (m->touch_layout) qv_puts(b, m->touch_layout);
        LeaveCriticalSection(&m->cs);
        qv_puts(b, "}");
        if (!qv_send(m, b)) return 0;
    }
    if (m->touch_ctx_dirty && InterlockedExchange(&m->touch_ctx_dirty, 0)) {
        b->len = 0; b->over = 0;
        qv_puts(b, "{\"t\":\"touch_context\",\"names\":");
        EnterCriticalSection(&m->cs);
        qv_puts(b, m->touch_ctx[0] ? m->touch_ctx : "[]");
        LeaveCriticalSection(&m->cs);
        qv_puts(b, "}");
        if (!qv_send(m, b)) return 0;
    }
    if (m->touch_ui_dirty && InterlockedExchange(&m->touch_ui_dirty, 0)) {
        b->len = 0; b->over = 0;
        qv_puts(b, "{\"t\":\"touch_ui\",\"regions\":");
        EnterCriticalSection(&m->cs);
        qv_puts(b, m->touch_ui[0] ? m->touch_ui : "[]");
        LeaveCriticalSection(&m->cs);
        qv_puts(b, "}");
        if (!qv_send(m, b)) return 0;
    }
    return 1;
}

/* Handle one message from Quiver on the thread that delivers callbacks. */
static void qv_dispatch(quiver_mod *m, const char *body, size_t n) {
    char t[16];
    const char *vs, *ve;
    int64_t seq;
    if (!qv_member_str(body, n, "t", t, sizeof t)) return;
    if (qv_streq(t, "welcome")) {
        if (qv_member(body, n, "values", &vs, &ve)) qv_deliver_values(m, vs, ve, -1, !(m->flags & QUIVER_NO_SNAPSHOT));
    } else if (qv_streq(t, "set")) {
        if (qv_member_int(body, n, "seq", &seq) && qv_member(body, n, "values", &vs, &ve)) qv_deliver_values(m, vs, ve, seq, 1);
    } else if (qv_streq(t, "action")) {
        qv_action(m, body, n);
    } else if (qv_streq(t, "viewport")) {
        qv_viewport(m, body, n);
    } else if (qv_streq(t, "touch_action")) {
        qv_touch_action(m, body, n);
    }
}

/* ---- the ring ---- */

static uint64_t qv_ld64(const volatile char *p) { return (uint64_t)InterlockedCompareExchange64((volatile LONG64 *)p, 0, 0); }

/* Map the ring Quiver made (`ring`): the file at path_win, checked like any file someone else
 * wrote (magic, layout, size, a mod ring, Quiver's nonce), then published for game threads. */
static void qv_ring_map(quiver_mod *m, const char *body, size_t n) {
    char path[1024], nonce[40];
    WCHAR wpath[1024];
    HANDLE f, map;
    LARGE_INTEGER size;
    char *view;
    uint32_t slots;
    int i;
    if (m->ring || !qv_member_str(body, n, "path_win", path, sizeof path)) return;
    if (!MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, 1024)) return;
    f = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    if (!GetFileSizeEx(f, &size) || size.QuadPart < QV_RING_HDR || size.QuadPart > QV_RING_HDR + 8192 * QV_RING_SLOT) { CloseHandle(f); return; }
    map = CreateFileMappingW(f, NULL, PAGE_READWRITE, 0, 0, NULL);
    CloseHandle(f);
    if (!map) return;
    view = (char *)MapViewOfFile(map, FILE_MAP_WRITE, 0, 0, 0);
    if (!view) { CloseHandle(map); return; }
    slots = *(volatile uint32_t *)(view + 16);
    if (qv_ld64(view) != QV_RING_MAGIC || *(volatile uint16_t *)(view + 8) != 1 || *(volatile uint16_t *)(view + 10) != QV_RING_HDR ||
        *(volatile uint16_t *)(view + 12) != QV_RING_SLOT || *(volatile uint32_t *)(view + 20) != 2 || slots < 16 || slots > 8192 ||
        (slots & (slots - 1)) != 0 || (LONGLONG)QV_RING_HDR + (LONGLONG)slots * QV_RING_SLOT > size.QuadPart)
        goto bad;
    if (qv_member_str(body, n, "nonce", nonce, sizeof nonce)) {
        static const char hexd[] = "0123456789abcdef";
        for (i = 0; i < 16; i++) {
            unsigned char b = (unsigned char)view[32 + i];
            if (nonce[2 * i] != hexd[b >> 4] || nonce[2 * i + 1] != hexd[b & 15]) goto bad;
        }
    }
    m->ring_slots = slots;
    m->ring_map = map;
    InterlockedExchangePointer((PVOID volatile *)&m->ring, view); /* publish (full barrier) */
    return;
bad:
    UnmapViewOfFile(view);
    CloseHandle(map);
}

/* The connection ended: unpublish the ring, wait (briefly) for writers inside it, unmap. A
 * writer that doesn't leave within a second keeps the view mapped (leaked, never unmapped
 * under it). */
static void qv_ring_unmap(quiver_mod *m) {
    char *view = (char *)InterlockedExchangePointer((PVOID volatile *)&m->ring, NULL);
    int i;
    InterlockedExchange(&m->perf_wanted, 0);
    if (!view) return;
    for (i = 0; i < 1000 && m->ring_users; i++) Sleep(i < 10 ? 0 : 1);
    if (m->ring_users) return;
    UnmapViewOfFile(view);
    CloseHandle(m->ring_map);
    m->ring_map = 0;
}

/* Append one record (16 words; word 0, the commit, is ours). quiver-perf's protocol:
 * reserve, claim the slot (CAS from an older lap to ours|BUSY, else drop), write, commit. */
static void qv_ring_push(quiver_mod *m, const uint64_t *w) {
    char *view;
    volatile LONG64 *slot;
    uint64_t i, want, c;
    int k;
    InterlockedIncrement(&m->ring_users);
    view = (char *)InterlockedCompareExchangePointer((PVOID volatile *)&m->ring, NULL, NULL);
    if (!view) {
        InterlockedDecrement(&m->ring_users);
        InterlockedIncrement(&m->st_dropped);
        return;
    }
    i = (uint64_t)InterlockedExchangeAdd64((volatile LONG64 *)(view + QV_OFF_RESERVE), 1);
    want = (i + 1) & ~QV_COMMIT_BUSY;
    slot = (volatile LONG64 *)(view + QV_RING_HDR + (size_t)(i & (uint64_t)(m->ring_slots - 1)) * QV_RING_SLOT);
    c = (uint64_t)InterlockedCompareExchange64(slot, 0, 0);
    for (;;) {
        uint64_t prev;
        if ((c & QV_COMMIT_BUSY) != 0 || c >= want) {
            InterlockedExchangeAdd64((volatile LONG64 *)(view + QV_OFF_DROPPED), 1);
            InterlockedDecrement(&m->ring_users);
            return;
        }
        prev = (uint64_t)InterlockedCompareExchange64(slot, (LONG64)(want | QV_COMMIT_BUSY), (LONG64)c);
        if (prev == c) break;
        c = prev;
    }
    for (k = 1; k < QV_RING_SLOT / 8; k++) slot[k] = (LONG64)w[k];
    InterlockedExchange64(slot, (LONG64)want); /* commit, after the words (full barrier) */
    InterlockedDecrement(&m->ring_users);
}

/* The SDK thread, while connected: ask for the ring once a ring metric was accepted, and
 * keep its heartbeat (at least once a second). */
static int qv_ring_tick(quiver_mod *m, qv_buf *b) {
    int i, nslots = (int)m->nslots, want = 0;
    LARGE_INTEGER now;
    if (!m->caps_rings) return 1;
    if (m->ring) {
        QueryPerformanceCounter(&now);
        if (now.QuadPart - m->ring_beat.QuadPart >= m->freq.QuadPart / 2) {
            m->ring_beat = now;
            InterlockedExchange64((volatile LONG64 *)(m->ring + QV_OFF_HEARTBEAT), now.QuadPart);
        }
        return 1;
    }
    if (m->ring_asked) return 1;
    for (i = 0; i < nslots; i++)
        if ((m->slots[i].kind == QUIVER_FRAME || m->slots[i].kind == QUIVER_SERIES) && m->slots[i].remote > 0) want = 1;
    if (!want) return 1;
    m->ring_asked = 1;
    b->len = 0; b->over = 0;
    qv_puts(b, "{\"t\":\"ring_req\",\"bytes\":");
    qv_put_u64(b, QV_RING_REQ);
    qv_puts(b, "}");
    return qv_send(m, b);
}

/* A message arrived on the SDK thread. Returns 0 to disconnect. */
static int qv_received(quiver_mod *m, const char *body, size_t n) {
    char t[16];
    InterlockedIncrement(&m->st_received);
    if (!qv_member_str(body, n, "t", t, sizeof t)) return 1;
    if (qv_streq(t, "welcome")) {
        int64_t proto = 0;
        m->caps_metrics = qv_has_cap(body, n, "metrics");
        m->caps_options = qv_has_cap(body, n, "options");
        m->caps_rings = m->caps_metrics && qv_has_cap(body, n, "rings");
        m->caps_touch = qv_has_cap(body, n, "touch");
        m->proto = qv_member_int(body, n, "proto", &proto) ? (int)proto : 0;
        InterlockedExchange(&m->connected, 1);
        m->backoff = 200;
    } else if (qv_streq(t, "metrics_ok")) {
        qv_metrics_ok(m, body, n);
        return 1;
    } else if (qv_streq(t, "ring")) {
        if (m->caps_rings) qv_ring_map(m, body, n);
        return 1;
    } else if (qv_streq(t, "perf_ctl")) {
        char on[8];
        if (qv_member_str(body, n, "rings", on, sizeof on)) InterlockedExchange(&m->perf_wanted, qv_streq(on, "on"));
        return 1;
    } else if (qv_streq(t, "bye")) {
        /* Quiver refused us (or is going away): come back much later. */
        m->backoff = 30000;
        return 0;
    } else if (!qv_streq(t, "set") && !qv_streq(t, "action") && !qv_streq(t, "viewport") && !qv_streq(t, "touch_action")) {
        return 1; /* newer messages: not used by this SDK */
    }
    if (m->flags & QUIVER_POLL) {
        qv_queue(m, &m->inq, body, n);
        if (qv_streq(t, "welcome")) {
            /* the welcome snapshot is queued like a set; nothing else to do now */
        }
    } else {
        qv_dispatch(m, body, n);
    }
    return 1;
}

static int qv_flush(quiver_mod *m, qv_buf *b, int force_m) {
    int i, nslots = (int)m->nslots, any = 0, sent_marks = 0;
    LARGE_INTEGER now;
    char *q;
    size_t qlen = 0, off;
    if (!m->connected) return 1;
    /* options this mod applies */
    if (InterlockedExchange(&m->opts_dirty, 0) && m->caps_options) {
        b->len = 0; b->over = 0;
        qv_puts(b, "{\"t\":\"options\",\"ids\":[");
        EnterCriticalSection(&m->cs);
        for (i = 0; i < m->nopts; i++) { if (i) qv_puts(b, ","); qv_put_str(b, m->opts[i], QV_ID); }
        LeaveCriticalSection(&m->cs);
        qv_puts(b, "]}");
        if (!qv_send(m, b)) return 0;
    }
    /* touch (3.2): the latest layout and contexts */
    if (!qv_touch_flush(m, b)) return 0;
    /* the stereo layout (protocol 3): the latest word only */
    if (m->stereo_dirty && m->proto >= 3 && InterlockedExchange(&m->stereo_dirty, 0)) {
        static const char *names[] = {"mono", "sbs", "hsbs", "tab", "htab"};
        LONG v;
        b->len = 0; b->over = 0;
        EnterCriticalSection(&m->cs);
        v = m->stereo;
        if (v > 0 && v <= 5) {
            qv_puts(b, "{\"t\":\"stereo\",\"layout\":\"");
            qv_puts(b, names[v - 1]);
            qv_puts(b, "\"");
            if (m->stereo_code[0]) { qv_puts(b, ",\"code\":"); qv_put_str(b, m->stereo_code, QV_STEREO_CODE); }
            if (m->stereo_text[0]) { qv_puts(b, ",\"text\":"); qv_put_str(b, m->stereo_text, QV_STEREO_TEXT); }
            qv_puts(b, "}");
        } else {
            qv_puts(b, "{\"t\":\"stereo\"}");
        }
        LeaveCriticalSection(&m->cs);
        if (v >= 0 && !qv_send(m, b)) return 0;
    }
    /* declarations not sent yet, batched and at most 4 a second (Quiver's limit) */
    QueryPerformanceCounter(&now);
    if (m->decl_dirty && m->caps_metrics && now.QuadPart - m->last_decl.QuadPart >= m->freq.QuadPart / 4 &&
        InterlockedExchange(&m->decl_dirty, 0)) {
        static const char *kinds[] = {"", "gauge", "counter", "series", "frame", "state", "text", "event"};
        nslots = (int)m->nslots; /* one declared since this flush began: the flag was for it too */
        b->len = 0; b->over = 0;
        qv_puts(b, "{\"t\":\"metrics\",\"defs\":[");
        for (i = 0; i < nslots; i++) {
            qv_slot *s = &m->slots[i];
            if (s->remote != QV_UNSENT) continue;
            InterlockedExchange(&s->remote, QV_SENT);
            if (any++) qv_puts(b, ",");
            /* the full id: surface and name are plain identifiers, nothing to escape */
            qv_puts(b, "{\"id\":\"");
            qv_puts(b, m->surface);
            qv_puts(b, ".");
            qv_puts(b, s->name);
            qv_puts(b, "\"");
            qv_puts(b, ",\"kind\":\"");
            qv_puts(b, kinds[s->kind]);
            qv_puts(b, "\"");
            if (s->desc) { qv_puts(b, ","); qv_puts(b, s->desc); }
            qv_puts(b, "}");
        }
        qv_puts(b, "]}");
        m->last_decl = now;
        if (any && !qv_send(m, b)) return 0;
    }
    /* control messages (changed, log, ack) */
    q = qv_take(m, &m->outq, &qlen);
    for (off = 0; q && off + 4 <= qlen;) {
        size_t n = (size_t)(unsigned char)q[off] | ((size_t)(unsigned char)q[off + 1] << 8) | ((size_t)(unsigned char)q[off + 2] << 16) | ((size_t)(unsigned char)q[off + 3] << 24);
        if (off + 4 + n > qlen) break;
        if (!qv_write(m, q + off + 4, n)) { qv_free(q); return 0; }
        off += 4 + n;
    }
    qv_free(q);
    if (!m->caps_metrics) return 1;
    /* marks (at most 2 per flush: 20 a second) */
    for (i = 0; i < QV_MARKS && sent_marks < 2; i++) {
        qv_mark *k = &m->marks[i];
        LONG r;
        if (k->state != 2) continue;
        r = m->slots[k->slot].remote;
        if (r == QV_UNSENT || r == QV_SENT) continue;
        if (r >= 0) {
            b->len = 0; b->over = 0;
            qv_puts(b, "{\"t\":\"mark\",\"index\":");
            qv_put_i64(b, r);
            qv_puts(b, ",\"ts\":");
            qv_put_i64(b, k->at);
            if (k->dur > 0) { qv_puts(b, ",\"dur\":"); qv_put_i64(b, k->dur); }
            if (k->has_label) { qv_puts(b, ",\"label\":"); qv_put_str(b, k->label, QV_WORD); }
            qv_puts(b, "}");
            sent_marks++;
            InterlockedExchange(&k->state, 0);
            if (!qv_send(m, b)) return 0;
        } else {
            InterlockedExchange(&k->state, 0);
            InterlockedIncrement(&m->st_dropped);
        }
    }
    /* coalesced values, at most every 100 ms */
    QueryPerformanceCounter(&now);
    if (!force_m && (now.QuadPart - m->last_m.QuadPart) < m->freq.QuadPart / 10) return 1;
    b->len = 0; b->over = 0;
    qv_puts(b, "{\"t\":\"m\",\"ts\":");
    qv_put_i64(b, now.QuadPart);
    qv_puts(b, ",\"v\":{");
    any = 0;
    for (i = 0; i < nslots; i++) {
        qv_slot *s = &m->slots[i];
        LONG r = s->remote;
        size_t mark = b->len;
        if (!s->dirty || r == QV_UNSENT || r == QV_SENT) continue;
        if (r < 0) { InterlockedExchange(&s->dirty, 0); continue; }
        if (s->kind == QUIVER_TEXT || s->kind == QUIVER_STATE) {
            char tmp[QV_TEXT + 1];
            if (InterlockedCompareExchange(&s->lock, 1, 0) != 0) continue; /* being written: next time */
            InterlockedExchange(&s->dirty, 0);
            qv_copy(tmp, s->text, sizeof tmp);
            InterlockedExchange(&s->lock, 0);
            if (any) qv_puts(b, ",");
            qv_puts(b, "\"");
            qv_put_i64(b, r);
            qv_puts(b, "\":");
            qv_put_str(b, tmp, QV_TEXT);
        } else {
            LONG64 bits;
            InterlockedExchange(&s->dirty, 0);
            bits = InterlockedCompareExchange64(&s->bits, 0, 0);
            if (any) qv_puts(b, ",");
            qv_puts(b, "\"");
            qv_put_i64(b, r);
            qv_puts(b, "\":");
            if (s->kind == QUIVER_COUNTER) {
                qv_put_u64(b, (uint64_t)bits);
            } else {
                double d;
                qv_copy(&d, &bits, sizeof d);
                if (!qv_put_double(b, d)) { b->len = mark; continue; }
            }
        }
        any = 1;
    }
    qv_puts(b, "}}");
    if (any) {
        m->last_m = now;
        if (!qv_send(m, b)) return 0;
    }
    return 1;
}

/* One connection, until it fails or we stop. */
static void qv_session(quiver_mod *m) {
    OVERLAPPED rov;
    HANDLE evs[3];
    char *tmp = m->rtmp;
    int pending = 0, i, nslots;
    DWORD got;
    qv_buf b;
    if (!qv_buf_init(&b, 4096, QV_MAX_FRAME)) return;
    m->rx_len = 0;
    m->caps_metrics = m->caps_options = m->caps_rings = m->ring_asked = m->caps_touch = 0;
    /* a layout and contexts said before hold for the new connection too */
    if (m->touch_layout) InterlockedExchange(&m->touch_layout_dirty, 1);
    if (m->touch_ctx[0]) InterlockedExchange(&m->touch_ctx_dirty, 1);
    if (m->touch_ui_set) InterlockedExchange(&m->touch_ui_dirty, 1);
    m->proto = 0;
    /* a stereo layout said before holds for the new connection too */
    if (m->stereo > 0) InterlockedExchange(&m->stereo_dirty, 1);
    /* Quiver forgets everything per connection: declare again, resend values. */
    nslots = (int)m->nslots;
    for (i = 0; i < nslots; i++) {
        if (m->slots[i].remote != QV_REFUSED) InterlockedExchange(&m->slots[i].remote, QV_UNSENT);
        if (m->slots[i].has) InterlockedExchange(&m->slots[i].dirty, 1);
    }
    InterlockedExchange(&m->decl_dirty, 1);
    InterlockedExchange(&m->opts_dirty, 1);
    qv_hello(m, &b);
    if (!qv_send(m, &b)) goto out;
    evs[0] = m->stop_ev;
    evs[1] = m->rev;
    evs[2] = m->wake_ev;
    for (;;) {
        DWORD w;
        if (!pending) {
            qv_zero(&rov, sizeof rov);
            rov.hEvent = m->rev;
            ResetEvent(m->rev);
            if (ReadFile(m->h, tmp, QV_READ, &got, &rov)) {
                SetEvent(m->rev); /* completed at once: handle below */
            } else if (GetLastError() != ERROR_IO_PENDING) {
                goto out;
            }
            pending = 1;
        }
        w = WaitForMultipleObjects(3, evs, FALSE, 100);
        if (w == WAIT_OBJECT_0) break;
        if (w == WAIT_OBJECT_0 + 1) {
            size_t off = 0;
            if (!GetOverlappedResult(m->h, &rov, &got, FALSE)) { pending = 0; goto out; }
            pending = 0;
            if (m->rx_len + got > QV_MAX_RX + 4) goto out;
            qv_copy(m->rx + m->rx_len, tmp, got);
            m->rx_len += got;
            while (m->rx_len - off >= 4) {
                const unsigned char *p = (const unsigned char *)m->rx + off;
                size_t n = (size_t)p[0] | ((size_t)p[1] << 8) | ((size_t)p[2] << 16) | ((size_t)p[3] << 24);
                if (n > QV_MAX_RX) goto out;
                if (m->rx_len - off - 4 < n) break;
                if (!qv_received(m, m->rx + off + 4, n)) goto out;
                off += 4 + n;
            }
            if (off) {
                size_t k;
                for (k = 0; k + off < m->rx_len; k++) m->rx[k] = m->rx[k + off];
                m->rx_len -= off;
            }
        }
        if (!qv_flush(m, &b, 0)) goto out;
        if (!qv_ring_tick(m, &b)) goto out;
    }
    /* stopping: send what's left and say bye (best effort) */
    qv_flush(m, &b, 1);
    b.len = 0; b.over = 0;
    qv_puts(&b, "{\"t\":\"bye\"}");
    qv_send(m, &b);
out:
    InterlockedExchange(&m->connected, 0);
    /* Quiver made the ring for this connection; the next one gets a new one. */
    qv_ring_unmap(m);
    if (pending) {
        CancelIo(m->h);
        GetOverlappedResult(m->h, &rov, &got, TRUE);
    }
    qv_buf_free(&b);
}

static DWORD WINAPI qv_thread(LPVOID arg) {
    quiver_mod *m = (quiver_mod *)arg;
    HMODULE self = m->self;
    for (;;) {
        DWORD wait;
        m->h = CreateFileW(m->pipe, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (m->h != INVALID_HANDLE_VALUE) {
            InterlockedIncrement(&m->st_connects);
            qv_session(m);
            CloseHandle(m->h);
            m->h = INVALID_HANDLE_VALUE;
        }
        wait = m->backoff;
        if (m->backoff < 10000) m->backoff *= 2;
        if (m->backoff > 10000 && wait < 30000) m->backoff = 10000;
        if (WaitForSingleObject(m->stop_ev, wait) == WAIT_OBJECT_0) break;
    }
    /* The thread holds a reference on the module, so the DLL can't vanish under it. */
    if (self) FreeLibraryAndExitThread(self, 0);
    return 0;
}

/* ---- public API ---- */

quiver_mod *quiver_open(const char *surface, const char *schema_utf8, unsigned flags) {
    quiver_mod *m;
    WCHAR wmod[MAX_PATH];
    DWORD n;
    HMODULE self = 0;
    int i;
    static const WCHAR prefix[] = {'\\', '\\', '.', '\\', 'p', 'i', 'p', 'e', '\\', 0};
    if (!qv_ident(surface, 48, 0) || surface[0] < 'a' || surface[0] > 'z') return &qv_noop_handle;
    m = (quiver_mod *)qv_alloc(sizeof *m);
    if (!m) return &qv_noop_handle;
    n = GetEnvironmentVariableW(L"QUIVER_MODS_PIPE", m->pipe, 260);
    for (i = 0; prefix[i] && n; i++)
        if (m->pipe[i] != prefix[i]) n = 0;
    if (n == 0 || n >= 260 || n <= 9) { qv_free(m); return &qv_noop_handle; }
    m->live = 1;
    m->flags = flags;
    qv_copy(m->surface, surface, qv_strlen(surface));
    m->backoff = 200;
    m->stereo = -1;
    m->h = INVALID_HANDLE_VALUE;
    QueryPerformanceFrequency(&m->freq);
    InitializeCriticalSection(&m->cs);
    m->slots = (qv_slot *)qv_alloc(sizeof(qv_slot) * QV_MAX_METRICS);
    m->opts = (char(*)[QV_ID + 1])qv_alloc((QV_ID + 1) * QV_MAX_OPTIONS);
    m->vals = (qv_kv *)qv_alloc(sizeof(qv_kv) * QV_MAX_VALUES);
    m->marks = (qv_mark *)qv_alloc(sizeof(qv_mark) * QV_MARKS);
    m->rx = (char *)qv_alloc(QV_MAX_RX + 4 + QV_READ);
    m->rtmp = (char *)qv_alloc(QV_READ);
    m->wbuf = (char *)qv_alloc(QV_MAX_FRAME + 4);
    qv_buf_init(&m->outq, 1024, QV_OUTQ);
    qv_buf_init(&m->inq, 1024, QV_INQ);
    qv_buf_init(&m->rej, 256, QV_REJ);
    if (schema_utf8) m->schema = qv_strdup(schema_utf8, QV_MAX_FRAME / 2);
    /* Name the module for Quiver's status list, and keep it loaded while the thread runs. */
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCWSTR)(const void *)&qv_noop_handle, &self)) {
        n = GetModuleFileNameW(self, wmod, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            DWORD start = n;
            while (start > 0 && wmod[start - 1] != '\\' && wmod[start - 1] != '/') start--;
            WideCharToMultiByte(CP_UTF8, 0, wmod + start, (int)(n - start), m->module, (int)sizeof m->module - 1, NULL, NULL);
        }
    }
    m->self = self;
    m->stop_ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    m->wake_ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    m->rev = CreateEventW(NULL, TRUE, FALSE, NULL);
    m->wev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!m->slots || !m->opts || !m->vals || !m->marks || !m->rx || !m->rtmp || !m->wbuf || !m->outq.p || !m->inq.p || !m->rej.p || !m->stop_ev ||
        !m->wake_ev || !m->rev || !m->wev)
        goto fail;
    /* CreateThread is fine in DllMain: the thread starts once the loader lock is free, and
     * nothing here waits for it. */
    m->thread = CreateThread(NULL, 0, qv_thread, m, 0, NULL);
    if (!m->thread) goto fail;
    return m;
fail:
    if (self) FreeLibrary(self);
    if (m->stop_ev) CloseHandle(m->stop_ev);
    if (m->wake_ev) CloseHandle(m->wake_ev);
    if (m->rev) CloseHandle(m->rev);
    if (m->wev) CloseHandle(m->wev);
    DeleteCriticalSection(&m->cs);
    qv_free(m->slots); qv_free(m->opts); qv_free(m->vals); qv_free(m->marks); qv_free(m->rx); qv_free(m->rtmp); qv_free(m->wbuf);
    qv_buf_free(&m->outq); qv_buf_free(&m->inq); qv_buf_free(&m->rej);
    qv_free(m->schema);
    qv_free(m);
    return &qv_noop_handle;
}

#define QV_LIVE(m) ((m) && (m)->live)

int quiver_connected(const quiver_mod *m) { return QV_LIVE(m) && m->connected ? 1 : 0; }

void quiver_on_values_cb(quiver_mod *m, quiver_on_values cb, void *user) {
    if (!QV_LIVE(m)) return;
    EnterCriticalSection(&m->cs);
    m->on_values = cb;
    m->values_user = user;
    LeaveCriticalSection(&m->cs);
}

void quiver_on_action_cb(quiver_mod *m, quiver_on_action cb, void *user) {
    if (!QV_LIVE(m)) return;
    EnterCriticalSection(&m->cs);
    m->on_action = cb;
    m->action_user = user;
    LeaveCriticalSection(&m->cs);
}

void quiver_on_viewport_cb(quiver_mod *m, quiver_on_viewport cb, void *user) {
    if (!QV_LIVE(m)) return;
    EnterCriticalSection(&m->cs);
    m->on_viewport = cb;
    m->viewport_user = user;
    LeaveCriticalSection(&m->cs);
}

void quiver_on_touch_action_cb(quiver_mod *m, quiver_on_touch_action cb, void *user) {
    if (!QV_LIVE(m)) return;
    EnterCriticalSection(&m->cs);
    m->on_touch_action = cb;
    m->touch_action_user = user;
    LeaveCriticalSection(&m->cs);
}

int quiver_touch_layout(quiver_mod *m, const char *json) {
    qv_js j;
    size_t n = qv_strlen(json);
    char *copy, *old;
    if (!json || n == 0 || n > QV_TOUCH_MAX) return 0;
    /* one JSON object, nothing after it (the bridge would drop a frame that isn't JSON) */
    j.p = json;
    j.end = json + n;
    qv_ws(&j);
    if (j.p >= j.end || *j.p != '{' || !qv_skip(&j, 0)) return 0;
    qv_ws(&j);
    if (j.p != j.end) return 0;
    if (!QV_LIVE(m)) return 1;
    copy = qv_strdup(json, QV_TOUCH_MAX);
    if (!copy) return 0;
    EnterCriticalSection(&m->cs);
    old = m->touch_layout;
    m->touch_layout = copy;
    LeaveCriticalSection(&m->cs);
    qv_free(old);
    InterlockedExchange(&m->touch_layout_dirty, 1);
    SetEvent(m->wake_ev);
    return 1;
}

int quiver_touch_context(quiver_mod *m, const char *names) {
    char out[QV_TOUCH_CTX];
    size_t o = 0, i = 0, len = 0;
    int count = 0;
    const char *s = names ? names : "";
    out[o++] = '[';
    for (;;) {
        char c = s[i];
        if (c == ',' || c == 0) {
            /* trim the name s[i - len .. i) */
            size_t a = i - len, b = i;
            while (a < b && (s[a] == ' ' || s[a] == '\t')) a++;
            while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t')) b--;
            if (b > a) {
                size_t k;
                if (b - a > 48 || ++count > 16 || o + (b - a) + 4 >= sizeof out) return 0;
                for (k = a; k < b; k++) {
                    char ch = s[k];
                    if (!((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_' || ch == '.' || ch == '-')) return 0;
                }
                if (count > 1) out[o++] = ',';
                out[o++] = '"';
                for (k = a; k < b; k++) out[o++] = s[k];
                out[o++] = '"';
            }
            len = 0;
            if (c == 0) break;
        } else {
            len++;
        }
        i++;
    }
    out[o++] = ']';
    out[o] = 0;
    if (!QV_LIVE(m)) return 1;
    EnterCriticalSection(&m->cs);
    qv_copy(m->touch_ctx, out, o + 1);
    LeaveCriticalSection(&m->cs);
    InterlockedExchange(&m->touch_ctx_dirty, 1);
    SetEvent(m->wake_ev);
    return 1;
}

int quiver_touch_ui(quiver_mod *m, const char *json) {
    qv_js j;
    const char *vs = 0, *ve = 0;
    size_t n = qv_strlen(json);
    if (n > QV_TOUCH_UI) return 0;
    if (n) {
        /* one JSON object, nothing after it, with a "regions" array */
        j.p = json;
        j.end = json + n;
        qv_ws(&j);
        if (j.p >= j.end || *j.p != '{' || !qv_skip(&j, 0)) return 0;
        qv_ws(&j);
        if (j.p != j.end) return 0;
        if (!qv_member(json, n, "regions", &vs, &ve) || vs >= ve || *vs != '[') return 0;
    }
    if (!QV_LIVE(m)) return 1;
    EnterCriticalSection(&m->cs);
    if (vs) qv_copy(m->touch_ui, vs, (size_t)(ve - vs));
    m->touch_ui[vs ? (size_t)(ve - vs) : 0] = 0;
    m->touch_ui_set = 1;
    LeaveCriticalSection(&m->cs);
    InterlockedExchange(&m->touch_ui_dirty, 1);
    SetEvent(m->wake_ev);
    return 1;
}

int quiver_handle_option(quiver_mod *m, const char *id) {
    int i, ok = 0;
    if (!QV_LIVE(m) || !qv_ident(id, QV_ID, 2)) return 0;
    EnterCriticalSection(&m->cs);
    for (i = 0; i < m->nopts; i++)
        if (qv_streq(m->opts[i], id)) ok = 1;
    if (!ok && m->nopts < QV_MAX_OPTIONS) {
        qv_copy(m->opts[m->nopts++], id, qv_strlen(id));
        ok = 1;
    }
    LeaveCriticalSection(&m->cs);
    InterlockedExchange(&m->opts_dirty, 1);
    SetEvent(m->wake_ev);
    return ok;
}

void quiver_reject(quiver_mod *m, const char *id, const char *reason) {
    qv_buf key;
    if (!QV_LIVE(m) || !qv_ident(id, QV_ID, 2) || m->deliver_tid != GetCurrentThreadId()) return;
    if (qv_buf_init(&key, 80, 80)) {
        int dup;
        qv_put_str(&key, id, QV_ID);
        qv_puts(&key, ":");
        qv_put(&key, "", 1); /* NUL */
        dup = !key.over && qv_contains(m->rej.p, m->rej.len, key.p);
        qv_buf_free(&key);
        if (dup) return;
    }
    if (m->rej.len) qv_puts(&m->rej, ",");
    qv_put_str(&m->rej, id, QV_ID);
    qv_puts(&m->rej, ":");
    qv_put_str(&m->rej, reason ? reason : "rejected by the mod", 200);
}

int quiver_get(quiver_mod *m, const char *id, char *buf, int buf_len) {
    int i, found = 0;
    if (buf && buf_len > 0) buf[0] = 0;
    if (!QV_LIVE(m) || !id || !buf || buf_len <= 0) return 0;
    EnterCriticalSection(&m->cs);
    for (i = 0; i < m->nvals; i++) {
        if (qv_streq(m->vals[i].id, id)) {
            size_t n = qv_cut(m->vals[i].text, (size_t)buf_len - 1);
            qv_copy(buf, m->vals[i].text, n);
            buf[n] = 0;
            found = 1;
            break;
        }
    }
    LeaveCriticalSection(&m->cs);
    return found;
}

void quiver_changed(quiver_mod *m, const char *id, const char *text, int persist) {
    qv_buf b;
    if (!QV_LIVE(m) || !qv_ident(id, QV_ID, 2) || !text) return;
    qv_cache_set(m, id, text);
    if (!qv_buf_init(&b, 256, QV_MAX_FRAME)) return;
    qv_puts(&b, "{\"t\":\"changed\",\"values\":{");
    qv_put_str(&b, id, QV_ID);
    qv_puts(&b, ":");
    qv_put_str(&b, text, 4096);
    qv_puts(&b, persist ? "},\"persist\":true}" : "},\"persist\":false}");
    qv_control(m, &b);
    qv_buf_free(&b);
}

/* Keep `s` in `to`; 1 if it's news. */
static int qv_keep(char *to, const char *s, size_t max) {
    size_t n = s ? qv_cut(s, max) : 0, i;
    for (i = 0; i < n && to[i] == s[i]; i++) {}
    if (i == n && !to[n]) return 0;
    qv_copy(to, s, n);
    to[n] = 0;
    return 1;
}

int quiver_set_stereo_layout(quiver_mod *m, const char *layout) {
    return quiver_set_stereo_layout_reason(m, layout, NULL, NULL);
}

int quiver_set_stereo_layout_reason(quiver_mod *m, const char *layout, const char *code, const char *text) {
    static const char *names[] = {"mono", "sbs", "hsbs", "tab", "htab"};
    const char *l = layout;
    LONG v = -1;
    int i, news;
    if (!l || qv_streq(l, "auto")) {
        v = 0;
    } else {
        if (l[0] == 's' && l[1] == 't' && l[2] == 'e' && l[3] == 'r' && l[4] == 'e' && l[5] == 'o' && l[6] == ':') l += 7;
        if (qv_streq(l, "off")) l = "mono";
        for (i = 0; i < 5; i++)
            if (qv_streq(l, names[i])) v = i + 1;
    }
    if (v < 0) return 0;
    if (!QV_LIVE(m)) return 1;
    /* Withdrawing a word never said says nothing. */
    if (v == 0 && m->stereo < 0) return 1;
    /* The same as ever, with no reason: no lock, for a mod that says it each frame. */
    if (!(code && *code) && !(text && *text) && !m->stereo_why && m->stereo == v) return 1;
    EnterCriticalSection(&m->cs);
    news = qv_keep(m->stereo_code, code, QV_STEREO_CODE);
    news |= qv_keep(m->stereo_text, text, QV_STEREO_TEXT);
    InterlockedExchange(&m->stereo_why, m->stereo_code[0] || m->stereo_text[0]);
    news |= InterlockedExchange(&m->stereo, v) != v;
    LeaveCriticalSection(&m->cs);
    if (news) {
        InterlockedExchange(&m->stereo_dirty, 1);
        SetEvent(m->wake_ev);
    }
    return 1;
}

void quiver_log(quiver_mod *m, int level, const char *text) {
    qv_buf b;
    if (!QV_LIVE(m) || !text) return;
    if (!qv_buf_init(&b, 256, QV_MAX_FRAME)) return;
    qv_puts(&b, "{\"t\":\"log\",\"level\":");
    qv_put_i64(&b, level < 0 ? 0 : level > 3 ? 3 : level);
    qv_puts(&b, ",\"text\":");
    qv_put_str(&b, text, 1024);
    qv_puts(&b, "}");
    qv_control(m, &b);
    qv_buf_free(&b);
}

void quiver_poll(quiver_mod *m) {
    char *q;
    size_t len = 0, off;
    if (!QV_LIVE(m) || !(m->flags & QUIVER_POLL) || !m->inq.len) return;
    q = qv_take(m, &m->inq, &len);
    for (off = 0; q && off + 4 <= len;) {
        size_t n = (size_t)(unsigned char)q[off] | ((size_t)(unsigned char)q[off + 1] << 8) | ((size_t)(unsigned char)q[off + 2] << 16) | ((size_t)(unsigned char)q[off + 3] << 24);
        if (off + 4 + n > len) break;
        qv_dispatch(m, q + off + 4, n);
        off += 4 + n;
    }
    qv_free(q);
}

void quiver_close(quiver_mod *m) {
    int i;
    if (!QV_LIVE(m)) return;
    SetEvent(m->stop_ev);
    if (WaitForSingleObject(m->thread, 1000) != WAIT_OBJECT_0) {
        /* The thread is stuck (e.g. called under the loader lock): leave it its memory. */
        return;
    }
    CloseHandle(m->thread);
    CloseHandle(m->stop_ev);
    CloseHandle(m->wake_ev);
    CloseHandle(m->rev);
    CloseHandle(m->wev);
    DeleteCriticalSection(&m->cs);
    for (i = 0; i < (int)m->nslots; i++) qv_free(m->slots[i].desc);
    for (i = 0; i < m->nvals; i++) qv_free(m->vals[i].text);
    qv_free(m->slots); qv_free(m->opts); qv_free(m->vals); qv_free(m->marks); qv_free(m->rx); qv_free(m->rtmp); qv_free(m->wbuf);
    qv_buf_free(&m->outq); qv_buf_free(&m->inq); qv_buf_free(&m->rej);
    qv_free(m->schema);
    qv_free(m->touch_layout);
    qv_free(m);
}

/* The members of a descriptor object, without its braces, if it is one object and doesn't
 * set id, name or kind itself. */
static char *qv_desc_members(const char *json) {
    qv_js j;
    int first = 1, r;
    char key[32];
    const char *open, *close;
    size_t n = qv_strlen(json);
    if (n > 8192) return 0;
    j.p = json;
    j.end = json + n;
    qv_ws(&j);
    open = j.p;
    if (!qv_obj_begin(&j)) return 0;
    while ((r = qv_obj_next(&j, &first, key, sizeof key)) == 1) {
        if (qv_streq(key, "id") || qv_streq(key, "name") || qv_streq(key, "kind")) return 0;
        if (!qv_skip(&j, 1)) return 0;
    }
    if (r < 0) return 0;
    close = j.p - 1;
    qv_ws(&j);
    if (j.p != j.end) return 0;
    open++;
    while (open < close && (*open == ' ' || *open == '\n' || *open == '\r' || *open == '\t')) open++;
    if (open == close) return 0;
    {
        char *d = (char *)qv_alloc((size_t)(close - open) + 1);
        if (d) qv_copy(d, open, (size_t)(close - open));
        return d;
    }
}

quiver_metric quiver_metric_declare(quiver_mod *m, const char *name, quiver_kind kind, const char *descriptor_json) {
    int i, found = -1;
    char *desc = 0;
    if (!QV_LIVE(m) || !qv_ident(name, QV_ID, 1) || (int)kind < QUIVER_GAUGE || (int)kind > QUIVER_EVENT) return QUIVER_NO_METRIC;
    /* the full id (surface.name) is at most 64 bytes */
    if (qv_strlen(m->surface) + 1 + qv_strlen(name) > QV_ID) return QUIVER_NO_METRIC;
    if (descriptor_json && !(desc = qv_desc_members(descriptor_json))) {
        /* an empty object is fine; anything else malformed is refused here */
        qv_js j;
        j.p = descriptor_json;
        j.end = descriptor_json + qv_strlen(descriptor_json);
        if (!(qv_lit(&j, '{') && qv_lit(&j, '}'))) return QUIVER_NO_METRIC;
    }
    EnterCriticalSection(&m->cs);
    for (i = 0; i < (int)m->nslots; i++)
        if (qv_streq(m->slots[i].name, name)) found = i;
    if (found >= 0) {
        LeaveCriticalSection(&m->cs);
        qv_free(desc);
        return m->slots[found].kind == (int)kind ? found : QUIVER_NO_METRIC;
    }
    if (m->nslots >= QV_MAX_METRICS) {
        LeaveCriticalSection(&m->cs);
        qv_free(desc);
        return QUIVER_NO_METRIC;
    }
    i = (int)m->nslots;
    qv_copy(m->slots[i].name, name, qv_strlen(name));
    m->slots[i].kind = (int)kind;
    m->slots[i].desc = desc;
    m->slots[i].remote = QV_UNSENT;
    InterlockedExchange(&m->nslots, i + 1); /* publish after the slot is filled */
    LeaveCriticalSection(&m->cs);
    InterlockedExchange(&m->decl_dirty, 1);
    SetEvent(m->wake_ev);
    return i;
}

int quiver_metric_status(const quiver_mod *m, quiver_metric h) {
    LONG r;
    if (!QV_LIVE(m) || h < 0 || h >= m->nslots) return -1;
    r = m->slots[h].remote;
    return r >= 0 ? 1 : r == QV_REFUSED ? -1 : 0;
}

static qv_slot *qv_slot_of(quiver_mod *m, quiver_metric h, int kind) {
    qv_slot *s;
    if (!QV_LIVE(m) || h < 0 || h >= m->nslots) return 0;
    s = &m->slots[h];
    return s->kind == kind ? s : 0;
}

void quiver_gauge(quiver_mod *m, quiver_metric h, double value) {
    qv_slot *s = qv_slot_of(m, h, QUIVER_GAUGE);
    LONG64 bits;
    if (!s) return;
    qv_copy(&bits, &value, sizeof bits);
    InterlockedExchange64(&s->bits, bits);
    s->has = 1;
    InterlockedExchange(&s->dirty, 1);
}

void quiver_count(quiver_mod *m, quiver_metric h, uint64_t delta) {
    qv_slot *s = qv_slot_of(m, h, QUIVER_COUNTER);
    if (!s) return;
    InterlockedExchangeAdd64(&s->bits, (LONG64)delta);
    s->has = 1;
    InterlockedExchange(&s->dirty, 1);
}

static void qv_set_text(quiver_mod *m, quiver_metric h, int kind, const char *utf8) {
    qv_slot *s = qv_slot_of(m, h, kind);
    size_t n;
    if (!s) return;
    if (InterlockedCompareExchange(&s->lock, 1, 0) != 0) { InterlockedIncrement(&m->st_dropped); return; }
    n = qv_cut(utf8 ? utf8 : "", kind == QUIVER_TEXT ? QV_TEXT : QV_WORD);
    qv_copy(s->text, utf8 ? utf8 : "", n);
    s->text[n] = 0;
    s->has = 1;
    InterlockedExchange(&s->dirty, 1);
    InterlockedExchange(&s->lock, 0);
}

void quiver_state(quiver_mod *m, quiver_metric h, const char *value) { qv_set_text(m, h, QUIVER_STATE, value); }
void quiver_text(quiver_mod *m, quiver_metric h, const char *utf8) { qv_set_text(m, h, QUIVER_TEXT, utf8); }

void quiver_readout(quiver_mod *m, const char *id, const char *text) {
    quiver_metric h;
    if (!QV_LIVE(m)) return;
    h = quiver_metric_declare(m, id, QUIVER_TEXT, 0);
    quiver_text(m, h, text);
}

void quiver_mark(quiver_mod *m, quiver_metric h, int64_t t_qpc, int64_t dur_qpc, const char *label) {
    qv_slot *s = qv_slot_of(m, h, QUIVER_EVENT);
    int i;
    LONG start;
    if (!s) return;
    start = InterlockedIncrement(&m->mark_next);
    for (i = 0; i < QV_MARKS; i++) {
        qv_mark *k = &m->marks[(start + i) & (QV_MARKS - 1)];
        if (InterlockedCompareExchange(&k->state, 1, 0) == 0) {
            size_t n = qv_cut(label ? label : "", QV_WORD);
            k->slot = h;
            k->at = t_qpc;
            k->dur = dur_qpc;
            k->has_label = label != 0;
            qv_copy(k->label, label ? label : "", n);
            k->label[n] = 0;
            InterlockedExchange(&k->state, 2);
            return;
        }
    }
    InterlockedIncrement(&m->st_dropped);
}

int64_t quiver_now(void) {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}

/* The record's metric index, or 0 (drop): the slot's kind and Quiver's 1-based index. */
static LONG qv_ring_index(quiver_mod *m, quiver_metric h, int kind) {
    qv_slot *s = qv_slot_of(m, h, kind);
    LONG r = s ? s->remote : 0;
    return r > 0 && r <= QV_MAX_METRICS ? r : 0;
}

void quiver_frame_submit(quiver_mod *m, quiver_metric h, const quiver_frame *fr) {
    uint64_t w[QV_RING_SLOT / 8];
    LONG idx;
    int nf, k;
    if (!QV_LIVE(m)) return;
    idx = qv_ring_index(m, h, QUIVER_FRAME);
    if (!idx || !fr || !m->ring) { InterlockedIncrement(&m->st_dropped); return; }
    nf = fr->nfields < 0 ? 0 : fr->nfields > 12 ? 12 : fr->nfields;
    w[0] = 0;
    /* metric u16, flags u8 (REAL/GENERATED/NOFG only), nfields u8, swapchain u32 */
    w[1] = (uint64_t)(uint16_t)idx | ((uint64_t)(fr->flags & 7u) << 16) | ((uint64_t)(unsigned)nf << 24) | ((uint64_t)fr->swapchain << 32);
    w[2] = fr->key;
    w[3] = (uint64_t)fr->t;
    for (k = 0; k < 12; k++) w[4 + k] = k < nf ? (uint64_t)fr->f[k] : 0;
    qv_ring_push(m, w);
}

void quiver_sample(quiver_mod *m, quiver_metric h, int64_t t_qpc, double value) {
    uint64_t w[QV_RING_SLOT / 8];
    LONG idx;
    int k;
    if (!QV_LIVE(m)) return;
    idx = qv_ring_index(m, h, QUIVER_SERIES);
    if (!idx || !m->ring || !(value == value)) { InterlockedIncrement(&m->st_dropped); return; }
    for (k = 0; k < 16; k++) w[k] = 0;
    w[1] = (uint64_t)(uint16_t)idx | ((uint64_t)1 << 24); /* nfields 1 */
    w[3] = (uint64_t)t_qpc;
    qv_copy(&w[4], &value, sizeof value); /* f[0]: the double's bits */
    qv_ring_push(m, w);
}

int quiver_perf_wanted(const quiver_mod *m) {
    return QV_LIVE(m) && m->ring && m->perf_wanted ? 1 : 0;
}

void quiver_get_stats(const quiver_mod *m, quiver_stats *out) {
    if (!out) return;
    qv_zero(out, sizeof *out);
    if (!QV_LIVE(m)) return;
    out->connects = (unsigned long)m->st_connects;
    out->sent = (unsigned long)m->st_sent;
    out->received = (unsigned long)m->st_received;
    out->dropped = (unsigned long)m->st_dropped;
}

#ifdef __cplusplus
}
#endif
#endif /* QUIVER_MOD_IMPLEMENTED */
#endif /* QUIVER_MOD_IMPLEMENTATION */
