#include "touch.h"
#include "gfx.h"
#include "input_host.h"
#include "present.h"
#include "layout.h"
#include "frame_host.h"
#include "ob_types.h"
#include "modern/mlayout.h"
#include <stddef.h>

// See touch.h for the frame shape. Everything here is per-frame state:
// regions and chrome requests are registered fresh each frame by whichever
// screen is active, consumed once in touch_frame, and cleared.

#define REGION_MAX 96

typedef enum {
    REGION_SCREEN,   // design-space rect -> key
    REGION_WINDOW,   // window-space rect (chrome button) -> key or char
    REGION_MAP,      // design-space tile viewport -> direction key
    REGION_ROW,      // design-space rect -> (list_id, row) for cursor lists
    REGION_GRID,     // design-space tile grid -> absolute (cx, cy)
    REGION_SCROLL,   // design-space list that a vertical drag scrolls
} RegionKind;

typedef struct {
    RegionKind kind;
    int x, y, w, h;
    bool priority;                // chrome: beats a squarely-hit world region
    int key;                      // REGION_SCREEN / REGION_WINDOW
    bool is_char;                 // REGION_WINDOW: inject as char, not key
    int tile_w, tile_h;           // REGION_MAP: the cell a tap steps from
    int cell_x, cell_y;
    int center_key;
    int list_id, row;             // REGION_ROW
    int step;                     // REGION_SCROLL: pixels of drag per row
} Region;

// Row / cell tapped last touch_frame, readable by this frame's update code.
static int s_tapped_list = 0;
static int s_tapped_row  = -1;
static int s_tapped_grid = 0;
static int s_tapped_cx, s_tapped_cy;

static Region   s_regions[REGION_MAX];
static int      s_region_count;

// The regions the last frame registered, kept when touch_frame clears the
// registry so a check (the --gallery's tap check) can ask what a drawn screen
// offered a finger. Nothing in play reads them.
static Region   s_last[REGION_MAX];
static int      s_last_count;
static int      s_any_key;        // touch_region_any, 0 = none
static int      s_last_any_key;

// The page on top (touch_page): what a tap nothing else took does. `first`:
// the regions registered before it -- under it -- are those below this index.
typedef struct { bool set, modal; int x, y, w, h, inside, outside, first; } PageTap;
static PageTap  s_page, s_last_page;
static unsigned s_chrome;         // requested this frame

// Hold-to-repeat over a map viewport. First step on the press edge, then
// repeats while held; each repeat is its own injected keypress.
static bool   s_press_on_map;
static double s_next_repeat;

// Prompt answer bar for this frame: 0 = none, 'y' = yes/no, 'n' = numeric
// (s_prompt_max buttons), 'a' = A/B.
static char s_prompt_bar;
static int  s_prompt_max;

#define REPEAT_FIRST_DELAY 0.35
#define REPEAT_INTERVAL    0.15

static void add_region(Region r) {
    if (s_region_count < REGION_MAX) s_regions[s_region_count++] = r;
}

void touch_region(int x, int y, int w, int h, int key) {
    Region r = { 0 };
    r.kind = REGION_SCREEN;
    r.x = x; r.y = y; r.w = w; r.h = h; r.key = key;
    add_region(r);
}

void touch_region_priority(int x, int y, int w, int h, int key) {
    Region r = { 0 };
    r.kind = REGION_SCREEN;
    r.x = x; r.y = y; r.w = w; r.h = h; r.key = key;
    r.priority = true;
    add_region(r);
}

void touch_region_any(int key) {
    s_any_key = key;
}

void touch_page(int x, int y, int w, int h, int inside_key, int outside_key, bool modal) {
    s_page.set = true;
    s_page.modal = modal;
    s_page.x = x; s_page.y = y; s_page.w = w; s_page.h = h;
    s_page.inside = inside_key;
    s_page.outside = outside_key;
    s_page.first = s_region_count;
}

static bool page_has(const PageTap *p, int sx, int sy) {
    return sx >= p->x && sy >= p->y && sx < p->x + p->w && sy < p->y + p->h;
}

static int page_key(const PageTap *p, int sx, int sy) {
    return page_has(p, sx, sy) ? p->inside : (p->modal ? p->outside : 0);
}

void touch_region_map(int x, int y, int w, int h,
                      int cell_x, int cell_y, int tile_w, int tile_h,
                      int center_key) {
    Region r = { 0 };
    r.kind = REGION_MAP;
    r.x = x; r.y = y; r.w = w; r.h = h;
    r.tile_w = tile_w; r.tile_h = tile_h;
    r.cell_x = cell_x; r.cell_y = cell_y;
    r.center_key = center_key;
    add_region(r);
}

void touch_region_scroll(int x, int y, int w, int h, int step) {
    Region r = { 0 };
    r.kind = REGION_SCROLL;
    r.x = x; r.y = y; r.w = w; r.h = h;
    r.step = step > 0 ? step : 1;
    add_region(r);
}

void touch_region_row(int x, int y, int w, int h, int list_id, int row) {
    Region r = { 0 };
    r.kind = REGION_ROW;
    r.x = x; r.y = y; r.w = w; r.h = h;
    r.list_id = list_id; r.row = row;
    add_region(r);
}

int touch_tapped_row(int list_id) {
    return (s_tapped_list == list_id) ? s_tapped_row : -1;
}
void touch_forget_tap(void) {
    s_tapped_list = 0;
    s_tapped_row  = -1;
    s_tapped_grid = 0;
}

void touch_region_grid(int x, int y, int w, int h,
                       int tile_w, int tile_h, int grid_id) {
    Region r = { 0 };
    r.kind = REGION_GRID;
    r.x = x; r.y = y; r.w = w; r.h = h;
    r.tile_w = tile_w; r.tile_h = tile_h;
    r.list_id = grid_id;
    add_region(r);
}

bool touch_tapped_cell(int grid_id, int *cx, int *cy) {
    if (s_tapped_grid != grid_id) return false;
    if (cx) *cx = s_tapped_cx;
    if (cy) *cy = s_tapped_cy;
    return true;
}

// The window buttons are legacy's (touch_draw_chrome): a modern screen asks
// for none, so a request made on a path both modes share is dropped here.
void touch_request(unsigned chrome) {
    if (CL_IS_MODERN) return;
    s_chrome |= chrome;
}

void touch_request_prompt_yesno(void)      { if (!CL_IS_MODERN) s_prompt_bar = 'y'; }
void touch_request_prompt_ab(void)         { if (!CL_IS_MODERN) s_prompt_bar = 'a'; }
void touch_request_prompt_numeric(int max) {
    if (CL_IS_MODERN) return;
    s_prompt_bar = 'n';
    s_prompt_max = (max < 1) ? 1 : (max > 5) ? 5 : max;
}

// ---- hit testing -----------------------------------------------------------

static bool rect_has(const Region *r, int px, int py) {
    return px >= r->x && py >= r->y && px < r->x + r->w && py < r->y + r->h;
}

// Direction sign pair -> numpad key, the same keys poll_direction reads.
static int direction_key(int dx, int dy) {
    static const int keys[3][3] = {
        { KEY_KP_7, KEY_KP_8, KEY_KP_9 },
        { KEY_KP_4, 0,        KEY_KP_6 },
        { KEY_KP_1, KEY_KP_2, KEY_KP_3 },
    };
    return keys[dy + 1][dx + 1];
}

static int map_region_key(const Region *r, int sx, int sy) {
    int dx = (sx >= r->cell_x + r->tile_w) - (sx < r->cell_x);
    int dy = (sy >= r->cell_y + r->tile_h) - (sy < r->cell_y);
    if (dx == 0 && dy == 0) return r->center_key;
    return direction_key(dx, dy);
}

// How far outside a region a tap still counts, in DESIGN pixels: enough to
// bring anything smaller than a touch unit up to one. A 20px status band on a
// phone is 13pt tall against Apple's 44pt minimum, and no amount of aiming
// fixes that -- but a tap that lands just below it plainly meant it.
//
// Applied as a SECOND pass over the regions, nearest first, so exact hits are
// never stolen from a neighbour and the forgiveness only decides taps that
// would otherwise have hit nothing at all.
static int touch_slack(void) {
    // Half a row in modern, fixed for the session; half a unit in legacy.
    if (CL_IS_MODERN) return ml_row_h() / 2;
    return present_window_len_to_design(touch_unit()) / 2;
}

static int rect_distance(const Region *r, int px, int py) {
    int dx = 0, dy = 0;
    if (px < r->x)              dx = r->x - px;
    else if (px >= r->x + r->w) dx = px - (r->x + r->w) + 1;
    if (py < r->y)              dy = r->y - py;
    else if (py >= r->y + r->h) dy = py - (r->y + r->h) + 1;
    return (dx > dy) ? dx : dy;         // Chebyshev: a square of slack
}

// What a tap at design pixel (sx, sy) reaches, over a set of regions and the
// page on top: the design-space half of a tap, pure, so the frame's own tap
// and a check of the last frame (touch_last_resolve) are one rule.
typedef enum { HIT_NONE = 0, HIT_KEY, HIT_ROW, HIT_GRID, HIT_MAP } HitKind;
typedef struct { HitKind kind; int key, list, row, cx, cy; } Hit;

// A region under the page on top takes no tap: under a modal page, none of
// them; under one that is not modal, none inside its rect.
static bool under_page(const PageTap *page, int i, int sx, int sy) {
    if (!page || !page->set || i >= page->first) return false;
    return page->modal || page_has(page, sx, sy);
}

static Hit resolve(const Region *regs, int n, const PageTap *page, int any_key, int sx, int sy) {
    Hit h = { HIT_NONE, 0, 0, -1, 0, 0 };

    // Chrome first, whatever registered before it: a band grown to a touch
    // unit overlaps the map's top row, and the map is registered earlier in
    // the frame. Only inside the chrome's own rect -- no extra reach.
    for (int i = 0; i < n; i++) {
        const Region *r = &regs[i];
        if (!r->priority || !rect_has(r, sx, sy) || under_page(page, i, sx, sy)) continue;
        h.kind = HIT_KEY; h.key = r->key;
        return h;
    }

    for (int i = 0; i < n; i++) {
        const Region *r = &regs[i];
        if (r->kind == REGION_WINDOW || r->kind == REGION_SCROLL || !rect_has(r, sx, sy)) continue;
        if (under_page(page, i, sx, sy)) continue;
        if (r->kind == REGION_MAP) {
            h.kind = HIT_MAP; h.key = map_region_key(r, sx, sy);
            return h;
        }
        if (r->kind == REGION_ROW) {
            h.kind = HIT_ROW; h.list = r->list_id; h.row = r->row;
            return h;
        }
        if (r->kind == REGION_GRID) {
            h.kind = HIT_GRID; h.list = r->list_id;
            h.cx = (sx - r->x) / r->tile_w;
            h.cy = (sy - r->y) / r->tile_h;
            return h;
        }
        h.kind = HIT_KEY; h.key = r->key;
        return h;
    }

    // Nothing was hit squarely. Take the nearest region within the slack --
    // small targets (the menu band, a narrow row) then behave as though they
    // were a full touch unit, without growing and overlapping each other.
    // With a page up, only its own regions, and only for a tap inside it.
    if (!page || !page->set || !page->modal || page_has(page, sx, sy)) {
        int slack = touch_slack();
        const Region *best = NULL;
        int best_d = slack + 1;
        for (int i = 0; i < n; i++) {
            const Region *r = &regs[i];
            if (r->kind != REGION_SCREEN && r->kind != REGION_ROW) continue;
            if (under_page(page, i, sx, sy)) continue;
            int d = rect_distance(r, sx, sy);
            if (d < best_d) { best_d = d; best = r; }
        }
        if (best) {
            if (best->kind == REGION_ROW) { h.kind = HIT_ROW; h.list = best->list_id; h.row = best->row; }
            else                          { h.kind = HIT_KEY; h.key = best->key; }
            return h;
        }
    }

    // A page is up: the tap is the page's -- inside it, nothing or its one
    // action; outside a floating page, its exit.
    if (page && page->set) {
        int key = page_key(page, sx, sy);
        if (key) { h.kind = HIT_KEY; h.key = key; }
        return h;
    }

    if (any_key) { h.kind = HIT_KEY; h.key = any_key; }
    return h;
}

#if defined(__EMSCRIPTEN__)
// Internal sentinel key for toggling the mobile web "More" command drawer.
#define TOUCH_KEY_TOGGLE_MORE (-100)
static bool s_more_open;

// Portrait gamepad-style D-pad timings and continuous hold/slide state.
#define DPAD_FIRST_DELAY  0.75
#define DPAD_REPEAT_STEP  0.48
#define DPAD_TURN_SETTLE  0.045

typedef struct {
    bool present;
    bool eight_way; // true when overworld or combat chrome is active
    int  cx, cy;    // center in window pixels
    int  r;         // visual outer radius in window pixels
} DpadGeom;

static DpadGeom s_dpad_geom;
static bool     s_dpad_active;
static int      s_dpad_dx, s_dpad_dy;
static double   s_dpad_last_step;
static double   s_dpad_next_step;
static unsigned s_dpad_ctx_chrome;
static char     s_dpad_ctx_prompt;
static int      s_dpad_ctx_any;

static bool dpad_hit_start(const DpadGeom *g, int wx, int wy) {
    if (!g->present) return false;
    long rx = (long)(wx - g->cx);
    long ry = (long)(wy - g->cy);
    long hit_r = (long)(g->r * 112 / 100);
    return rx * rx + ry * ry <= hit_r * hit_r;
}

static void dpad_eval(const DpadGeom *g, int wx, int wy, int *dx, int *dy) {
    int rx = wx - g->cx;
    int ry = wy - g->cy;
    int dead_r = g->r * 20 / 100;
    if (dead_r < 8) dead_r = 8;
    if ((long)rx * rx + (long)ry * ry < (long)dead_r * dead_r) {
        *dx = 0;
        *dy = 0;
        return;
    }
    int ax = rx < 0 ? -rx : rx;
    int ay = ry < 0 ? -ry : ry;
    if (g->eight_way) {
        // 8 equal 45-degree sectors (tan(22.5 deg) ~= 414 / 1000).
        if ((long)ay * 1000 < (long)ax * 414) {
            *dx = (rx > 0) ? 1 : -1;
            *dy = 0;
        } else if ((long)ax * 1000 < (long)ay * 414) {
            *dx = 0;
            *dy = (ry > 0) ? 1 : -1;
        } else {
            *dx = (rx > 0) ? 1 : -1;
            *dy = (ry > 0) ? 1 : -1;
        }
    } else {
        if (ax >= ay) {
            *dx = (rx > 0) ? 1 : -1;
            *dy = 0;
        } else {
            *dx = 0;
            *dy = (ry > 0) ? 1 : -1;
        }
    }
}

static int dpad_dir_key(int dx, int dy) {
    if (dx == 0 && dy == -1)  return KEY_UP;
    if (dx == 0 && dy == 1)   return KEY_DOWN;
    if (dx == -1 && dy == 0)  return KEY_LEFT;
    if (dx == 1 && dy == 0)   return KEY_RIGHT;
    if (dx == -1 && dy == -1) return KEY_KP_7;
    if (dx == 1 && dy == -1)  return KEY_KP_9;
    if (dx == -1 && dy == 1)  return KEY_KP_1;
    if (dx == 1 && dy == 1)   return KEY_KP_3;
    return 0;
}
#endif

// Resolve a tap at window position (wx,wy). Chrome buttons sit on top, then
// design-space regions, then the page, then the any-key fallback. `*was_map`
// reports a map viewport hit so the caller can arm hold-to-repeat.
static void resolve_tap(int wx, int wy, bool *was_map) {
    *was_map = false;

    for (int i = 0; i < s_region_count; i++) {
        const Region *r = &s_regions[i];
        if (r->kind != REGION_WINDOW || !rect_has(r, wx, wy)) continue;
#if defined(__EMSCRIPTEN__)
        if (r->key == TOUCH_KEY_TOGGLE_MORE) {
            s_more_open = !s_more_open;
            return;
        }
        if (s_more_open) {
            s_more_open = false;
            if (r->key == KEY_ESCAPE) return;
        }
#endif
        if (r->is_char) input_host_inject_char(r->key);
        else            input_host_inject_key(r->key);
        return;
    }

    int sx, sy;
    if (!present_window_to_screen(wx, wy, &sx, &sy)) return;

    Hit h = resolve(s_regions, s_region_count, &s_page, s_any_key, sx, sy);
    switch (h.kind) {
    case HIT_MAP:
        if (h.key) { input_host_inject_key(h.key); *was_map = true; }
        break;
    case HIT_ROW:
        s_tapped_list = h.list;
        s_tapped_row  = h.row;
        break;
    case HIT_GRID:
        s_tapped_grid = h.list;
        s_tapped_cx = h.cx;
        s_tapped_cy = h.cy;
        break;
    case HIT_KEY:
        input_host_inject_key(h.key);
        break;
    case HIT_NONE:
        break;
    }
}

// Drag scrolling: a press inside a scrolling list waits. Moving the finger a
// row's height moves the list one row (the finger up shows later rows, as a
// Down press does); letting go without moving is the tap, resolved then.
#define DRAG_SLOP 10
static bool s_drag;           // a press is being held over a scrolling list
static bool s_drag_moved;
static int  s_drag_wx, s_drag_wy;   // where it went down (window)
static int  s_drag_last_sy;         // screen y at the last step
static int  s_drag_step;

static const Region *scroll_region_at(int sx, int sy) {
    for (int i = 0; i < s_region_count; i++)
        if (s_regions[i].kind == REGION_SCROLL && rect_has(&s_regions[i], sx, sy) &&
            !under_page(&s_page, i, sx, sy))
            return &s_regions[i];
    return NULL;
}

void touch_frame(void) {
    input_host_clear_injected();
    input_touch_sample();
    s_tapped_list = 0;
    s_tapped_row  = -1;
    s_tapped_grid = 0;

    int wx, wy;
    int sx, sy;
#if defined(__EMSCRIPTEN__)
    unsigned ctx_chrome = s_chrome & (TOUCH_CHROME_OVERWORLD | TOUCH_CHROME_COMBAT |
                                      TOUCH_CHROME_CLASS_SEL | TOUCH_CHROME_BACK);
    char ctx_prompt = s_prompt_bar;
    int  ctx_any    = s_any_key;
#endif
    if (s_drag) {
        if (input_touch_down(&wx, &wy)) {
            if (present_window_to_screen(wx, wy, &sx, &sy)) {
                int dy = sy - s_drag_last_sy;
                if (!s_drag_moved && (dy > DRAG_SLOP || dy < -DRAG_SLOP)) s_drag_moved = true;
                if (s_drag_moved && (dy >= s_drag_step || dy <= -s_drag_step)) {
                    input_host_inject_key(dy < 0 ? KEY_DOWN : KEY_UP);   // one row a frame
                    s_drag_last_sy += dy < 0 ? -s_drag_step : s_drag_step;
                }
            }
        } else {
            if (!s_drag_moved) {                       // no movement: it was a tap
                bool on_map;
                resolve_tap(s_drag_wx, s_drag_wy, &on_map);
            }
            s_drag = false;
        }
#if defined(__EMSCRIPTEN__)
    } else if (s_dpad_active) {
        if (!s_dpad_geom.present || !input_touch_down(&wx, &wy) ||
            ctx_chrome != s_dpad_ctx_chrome ||
            ctx_prompt != s_dpad_ctx_prompt ||
            ctx_any    != s_dpad_ctx_any) {
            s_dpad_active = false;
            s_dpad_dx = 0;
            s_dpad_dy = 0;
        } else {
            int dx = 0, dy = 0;
            dpad_eval(&s_dpad_geom, wx, wy, &dx, &dy);
            double now = frame_host_time();
            if (dx == 0 && dy == 0) {
                s_dpad_dx = 0;
                s_dpad_dy = 0;
            } else if (dx != s_dpad_dx || dy != s_dpad_dy) {
                bool was_idle = (s_dpad_dx == 0 && s_dpad_dy == 0);
                s_dpad_dx = dx;
                s_dpad_dy = dy;
                double by_cadence = s_dpad_last_step + DPAD_REPEAT_STEP;
                double by_settle  = now + DPAD_TURN_SETTLE;
                if (was_idle && s_dpad_last_step == 0.0)
                    s_dpad_next_step = by_settle;
                else
                    s_dpad_next_step = (by_cadence > by_settle) ? by_cadence : by_settle;
            } else if (now >= s_dpad_next_step) {
                int k = dpad_dir_key(dx, dy);
                if (k) input_host_inject_key(k);
                s_dpad_last_step = now;
                s_dpad_next_step = now + DPAD_REPEAT_STEP;
            }
        }
    } else if (input_touch_pressed(&wx, &wy) && !present_layout_changed() &&
               dpad_hit_start(&s_dpad_geom, wx, wy)) {
        double now = frame_host_time();
        s_dpad_active     = true;
        s_press_on_map    = false;
        s_dpad_ctx_chrome = ctx_chrome;
        s_dpad_ctx_prompt = ctx_prompt;
        s_dpad_ctx_any    = ctx_any;
        dpad_eval(&s_dpad_geom, wx, wy, &s_dpad_dx, &s_dpad_dy);
        if (s_dpad_dx != 0 || s_dpad_dy != 0) {
            int k = dpad_dir_key(s_dpad_dx, s_dpad_dy);
            if (k) input_host_inject_key(k);
            s_dpad_last_step = now;
            s_dpad_next_step = now + DPAD_FIRST_DELAY;
        } else {
            s_dpad_last_step = 0.0;
            s_dpad_next_step = now;
        }
#endif
    } else if (input_touch_pressed(&wx, &wy) && present_window_to_screen(wx, wy, &sx, &sy) &&
               scroll_region_at(sx, sy)) {
        const Region *sr = scroll_region_at(sx, sy);
        s_drag = true;
        s_drag_moved = false;
        s_drag_wx = wx; s_drag_wy = wy;
        s_drag_last_sy = sy;
        s_drag_step = sr->step;
    } else if (input_touch_pressed(&wx, &wy) && present_layout_changed()) {
        // The screen changed under the finger this frame (the window was
        // resized): what it aimed at is not where it was, so the tap is
        // dropped rather than landing on whatever moved there.
        s_press_on_map = false;
    } else if (input_touch_pressed(&wx, &wy)) {
        resolve_tap(wx, wy, &s_press_on_map);
        s_next_repeat = frame_host_time() + REPEAT_FIRST_DELAY;
    } else if (s_press_on_map && input_touch_down(&wx, &wy)) {
        if (frame_host_time() >= s_next_repeat) {
            bool on_map;
            resolve_tap(wx, wy, &on_map);
            if (!on_map) s_press_on_map = false;   // finger drifted off
            s_next_repeat = frame_host_time() + REPEAT_INTERVAL;
        }
    } else if (!input_touch_down(NULL, NULL)) {
        s_press_on_map = false;
    }

    for (int i = 0; i < s_region_count; i++) s_last[i] = s_regions[i];
    s_last_count = s_region_count;
    s_last_page = s_page;
    s_last_any_key = s_any_key;
    s_page.set = false;
    s_region_count = 0;
    s_any_key = 0;
    s_chrome = 0;
    s_prompt_bar = 0;
#if defined(__EMSCRIPTEN__)
    s_dpad_geom.present = false;
#endif
}

// ---- the last frame's regions ------------------------------------------------

bool touch_last_hit(int sx, int sy, int *list_id, int *row, int *key) {
    // The design-space half of resolve_tap, over the last frame's regions: what
    // a finger at (sx, sy) would reach, the first region registered winning.
    if (list_id) *list_id = 0;
    if (row) *row = -1;
    if (key) *key = 0;
    for (int i = 0; i < s_last_count; i++) {          // chrome first, as resolve_tap does
        const Region *r = &s_last[i];
        if (!r->priority || !rect_has(r, sx, sy)) continue;
        if (key) *key = r->key;
        return true;
    }
    for (int i = 0; i < s_last_count; i++) {
        const Region *r = &s_last[i];
        if (r->kind == REGION_WINDOW || r->kind == REGION_SCROLL || !rect_has(r, sx, sy)) continue;
        if (r->kind == REGION_ROW) {
            if (list_id) *list_id = r->list_id;
            if (row) *row = r->row;
        } else if (r->kind == REGION_GRID) {
            if (list_id) *list_id = r->list_id;
        } else if (r->kind == REGION_MAP) {
            if (key) *key = map_region_key(r, sx, sy);
        } else if (key) {
            *key = r->key;
        }
        return true;
    }
    return false;
}

static bool last_rect(const Region *r, int *x, int *y, int *w, int *h) {
    if (x) *x = r->x;
    if (y) *y = r->y;
    if (w) *w = r->w;
    if (h) *h = r->h;
    return true;
}

bool touch_last_row_rect(int list_id, int row, int *x, int *y, int *w, int *h) {
    for (int i = 0; i < s_last_count; i++)
        if (s_last[i].kind == REGION_ROW && s_last[i].list_id == list_id && s_last[i].row == row)
            return last_rect(&s_last[i], x, y, w, h);
    return false;
}

int touch_last_page_key(int sx, int sy) {
    return s_last_page.set ? page_key(&s_last_page, sx, sy) : -1;
}

bool touch_last_resolve(int sx, int sy, int *list_id, int *row, int *key) {
    Hit h = resolve(s_last, s_last_count, &s_last_page, s_last_any_key, sx, sy);
    if (list_id) *list_id = (h.kind == HIT_ROW || h.kind == HIT_GRID) ? h.list : 0;
    if (row) *row = h.kind == HIT_ROW ? h.row : -1;
    if (key) *key = (h.kind == HIT_KEY || h.kind == HIT_MAP) ? h.key : 0;
    return h.kind != HIT_NONE;
}

bool touch_last_key_rect(int key, int *x, int *y, int *w, int *h) {
    for (int i = 0; i < s_last_count; i++)
        if (s_last[i].kind == REGION_SCREEN && s_last[i].key == key)
            return last_rect(&s_last[i], x, y, w, h);
    return false;
}

// ---- chrome ----------------------------------------------------------------
//
// Buttons draw with raylib's default font in window pixels: this is host
// furniture like the letterbox itself, not pack art, so it does not go
// through bfont or the render target.

typedef struct { const char *label; int key; } Button;

// A touch control's size in WINDOW pixels, from the one number that tracks
// physical size across every device we ship on: the short side of the window.
// Apple asks for 44pt and Android for 48dp; on the phones this runs on that is
// very close to 11% of the short side (iPhone 12: 44/390pt; Pixel 6:
// 44/411dp). The 44px floor keeps a small desktop window sane.
//
// Everything in this file sizes itself from this rather than from a pixel
// count, because a pixel count means something different on every screen --
// which is how the keyboard ended up with 15pt keys.
int touch_unit(void) {
    int w = frame_host_window_width(), h = frame_host_window_height();
    int shortest = (w < h) ? w : h;
    // A tablet's short side is two phones' worth; a finger is not. Modern's
    // unit stops growing at a large phone's short side (1284 device pixels,
    // an iPhone Pro Max: 141 px, 47 pt), or an iPad's rows are twice a
    // finger and its menus cannot show whole.
    if (CL_IS_MODERN && shortest > 1284) shortest = 1284;
    int u = shortest * 11 / 100;
    return (u < 44) ? 44 : u;
}

int touch_unit_design(void) {
    if (CL_IS_MODERN) return ml_row_h();
    int u = present_window_len_to_design(touch_unit());
    return u < 1 ? 1 : u;
}

#if defined(__EMSCRIPTEN__)
static bool pad_is_pressed(int x, int y, int w, int h) {
    int tx, ty;
    if (!input_touch_down(&tx, &ty)) return false;
    return tx >= x && ty >= y && tx < x + w && ty < y + h;
}

// Styled rounded button used across the mobile web control deck.
// tone: 0 = default, 1 = primary (ENTER/active), 2 = back/cancel (ESC active),
//       3 = muted (ESC idle).
static void web_button(int x, int y, int w, int h,
                       const char *label, int key, bool is_char, int tone) {
    bool hot = pad_is_pressed(x, y, w, h);
    Color bg, bdr, fg;
    if (hot) {
        bg  = (Color){ 72, 78, 102, 245 };
        bdr = (Color){ 215, 220, 245, 255 };
        fg  = (Color){ 255, 255, 255, 255 };
    } else if (tone == 1) {
        bg  = (Color){ 44, 46, 58, 240 };
        bdr = (Color){ 195, 170, 95, 255 };
        fg  = (Color){ 245, 242, 225, 255 };
    } else if (tone == 2) {
        bg  = (Color){ 48, 36, 42, 235 };
        bdr = (Color){ 170, 115, 120, 255 };
        fg  = (Color){ 240, 225, 228, 255 };
    } else if (tone == 3) {
        bg  = (Color){ 26, 28, 36, 200 };
        bdr = (Color){ 75, 78, 95, 210 };
        fg  = (Color){ 140, 145, 165, 220 };
    } else {
        bg  = (Color){ 36, 38, 48, 235 };
        bdr = (Color){ 115, 120, 145, 255 };
        fg  = (Color){ 232, 234, 242, 255 };
    }
    gfx_rect_rounded(x, y, w, h, 0.22f, 6, bg);
    gfx_rect_rounded_lines(x, y, w, h, 0.22f, 6, bdr);

    int fs = h * 42 / 100;
    if (fs < 10) fs = 10;
    int tw = gfx_label_width(label, fs);
    while (tw > w - 12 && fs > 8) { fs -= 2; tw = gfx_label_width(label, fs); }
    gfx_label(label, x + (w - tw) / 2, y + (h - fs) / 2, fs, fg);

    Region r = { 0 };
    r.kind = REGION_WINDOW;
    r.x = x; r.y = y; r.w = w; r.h = h;
    r.key = key; r.is_char = is_char;
    add_region(r);
}
#endif

static void chrome_button(int x, int y, int w, int h,
                          const char *label, int key, bool is_char) {
#if defined(__EMSCRIPTEN__)
    web_button(x, y, w, h, label, key, is_char, 0);
#else
    gfx_rect(x, y, w, h, (Color){ 36, 36, 44, 230 });
    gfx_rect_lines(x, y, w, h, (Color){ 130, 130, 150, 255 });
    int fs = h / 2 < 10 ? 10 : h / 2;
    int tw = gfx_label_width(label, fs);
    while (tw > w - 6 && fs > 8) { fs -= 2; tw = gfx_label_width(label, fs); }
    gfx_label(label, x + (w - tw) / 2, y + (h - fs) / 2, fs,
              (Color){ 230, 230, 230, 255 });

    Region r = { 0 };
    r.kind = REGION_WINDOW;
    r.x = x; r.y = y; r.w = w; r.h = h;
    r.key = key; r.is_char = is_char;
    add_region(r);
#endif
}

#if defined(__EMSCRIPTEN__)
// Lowest y-coordinate occupied by any contextual bar drawn below the game this
// frame so the bottom handheld deck always sits cleanly underneath it.
static int s_bar_bottom;
#endif

// Lay a button list out in rows across the bottom of the window. Prefers
// the letterbox margin below the game; if there is none, overlays the
// bottom edge of the game area instead.
static void chrome_bar(const Button *btns, int count) {
    int win_w = frame_host_window_width(), win_h = frame_host_window_height();
    int gx, gy, gw, gh;
    present_last_dst(&gx, &gy, &gw, &gh);

    int u = touch_unit();
    int bw = u * 3 / 2, bh = u, gap = u / 6;
    int per_row = (win_w - gap) / (bw + gap);
    if (per_row < 1) per_row = 1;
    if (per_row > count) per_row = count;
    int rows = (count + per_row - 1) / per_row;

    int bar_h = rows * (bh + gap) + gap;
    int margin_bottom = win_h - (gy + gh);
    int y0 = (margin_bottom >= bar_h) ? gy + gh + gap
                                      : win_h - bar_h + gap;

    for (int i = 0; i < count; i++) {
        int row = i / per_row;
        int in_row = (row == rows - 1) ? count - row * per_row : per_row;
        int row_w = in_row * (bw + gap) - gap;
        int x0 = (win_w - row_w) / 2;
        int col = i - row * per_row;
        chrome_button(x0 + col * (bw + gap), y0 + row * (bh + gap),
                      bw, bh, btns[i].label, btns[i].key, false);
    }
#if defined(__EMSCRIPTEN__)
    {
        int bottom = y0 + rows * (bh + gap);
        if (bottom > s_bar_bottom) s_bar_bottom = bottom;
    }
#endif
}

static void chrome_corner(void) {
    int win_w = frame_host_window_width();
    int win_h = frame_host_window_height();
    int u = touch_unit();
    int bw = u * 3 / 2, gap = u / 6;
#if defined(__EMSCRIPTEN__)
    // Portrait: ESC lives below the game inside the bottom deck (never above
    // the game screen). When keyboard or digits hide the deck, place ESC
    // cleanly right below the game screen.
    if (win_h > win_w) {
        if ((s_chrome & (TOUCH_CHROME_KEYBOARD | TOUCH_CHROME_DIGITS)) &&
            (s_chrome & TOUCH_CHROME_BACK)) {
            int gx, gy, gw, gh;
            present_last_dst(&gx, &gy, &gw, &gh);
            int margin_x = win_w / 18;
            int y = gy + gh + gap;
            if (s_bar_bottom > y) y = s_bar_bottom;
            web_button(win_w - margin_x - bw, y, bw, u, "ESC", KEY_ESCAPE, false, 2);
        }
        return;
    }
    // Landscape: keep ESC/OK ergonomically at bottom-right under the thumb.
    int x = win_w - bw - gap, y = win_h - u - gap;
    if (s_chrome & TOUCH_CHROME_BACK) {
        web_button(x, y, bw, u, "ESC", KEY_ESCAPE, false, 2);
        x -= bw + gap;
    }
    if (s_chrome & TOUCH_CHROME_CONFIRM)
        web_button(x, y, bw, u, "OK", KEY_ENTER, false, 1);
#else
    (void)win_h;
    int x = win_w - bw - gap, y = gap;
    if (s_chrome & TOUCH_CHROME_BACK) {
        chrome_button(x, y, bw, u, "ESC", KEY_ESCAPE, false);
        x -= bw + gap;
    }
    if (s_chrome & TOUCH_CHROME_CONFIRM)
        chrome_button(x, y, bw, u, "OK", KEY_ENTER, false);
#endif
}

static void chrome_digits(void) {
    static const char *labels[4][3] = {
        { "7", "8", "9" }, { "4", "5", "6" },
        { "1", "2", "3" }, { "<", "0", "OK" },
    };
    int bw = touch_unit(), gap = bw / 6;
    int win_w = frame_host_window_width(), win_h = frame_host_window_height();
    int total_w = 3 * bw + 2 * gap;
    int total_h = 4 * bw + 3 * gap;
#if defined(__EMSCRIPTEN__)
    int x0, y0;
    if (win_h > win_w) {
        int gx, gy, gw, gh;
        present_last_dst(&gx, &gy, &gw, &gh);
        x0 = (win_w - total_w) / 2;
        y0 = gy + gh + gap * 2;
        if (s_bar_bottom > y0) y0 = s_bar_bottom + gap;
        if (y0 + total_h > win_h - gap) y0 = win_h - total_h - gap;
        if (y0 < gy + gh + gap) y0 = gy + gh + gap;
    } else {
        x0 = win_w - total_w - gap;
        y0 = win_h - total_h - gap;
    }
#else
    int x0 = win_w - total_w - gap;
    int y0 = win_h - total_h - gap;
#endif
    for (int r = 0; r < 4; r++) {
        for (int c = 0; c < 3; c++) {
            const char *l = labels[r][c];
            int key;
            if      (l[0] == '<')  key = KEY_BACKSPACE;
            else if (l[0] == 'O')  key = KEY_ENTER;
            else                   key = KEY_ZERO + (l[0] - '0');
            chrome_button(x0 + c * (bw + gap), y0 + r * (bw + gap),
                          bw, bw, l, key, false);
        }
    }
}

static void chrome_keyboard(void) {
    static const char *rows[3] = { "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" };
    int win_w = frame_host_window_width(), win_h = frame_host_window_height();
    int u = touch_unit();
    int gap = u / 6;
    // Ten keys and eleven gaps across; keep keys within the viewport width
    // so narrow portrait screens never clip Q/P at the edges.
    int bw = (win_w - 11 * gap) / 10;
    if (bw < 16) bw = 16;
    int bh = u;
    int y0 = win_h - 4 * (bh + gap) - gap;

    char label[2] = { 0, 0 };
    for (int r = 0; r < 3; r++) {
        int n = 0;
        while (rows[r][n]) n++;
        int x0 = (win_w - (n * (bw + gap) - gap)) / 2;
        for (int c = 0; c < n; c++) {
            label[0] = rows[r][c];
            chrome_button(x0 + c * (bw + gap), y0 + r * (bh + gap),
                          bw, bh, label, rows[r][c], true);
        }
    }
    // Space / backspace / enter row.
    int y = y0 + 3 * (bh + gap);
    int sw = 4 * (bw + gap) - gap;
    int x0 = (win_w - (sw + 2 * (2 * bw + gap) + 2 * gap)) / 2;
    chrome_button(x0, y, 2 * bw, bh, "<-", KEY_BACKSPACE, false);
    chrome_button(x0 + 2 * bw + gap, y, sw, bh, "SPACE", ' ', true);
    chrome_button(x0 + 2 * bw + gap + sw + gap, y, 2 * bw, bh,
                  "OK", KEY_ENTER, false);
}

static void chrome_prompt_bar(void) {
    if (s_prompt_bar == 'y') {
        static const Button btns[] = { { "Yes", KEY_Y }, { "No", KEY_N } };
        chrome_bar(btns, 2);
    } else if (s_prompt_bar == 'a') {
        static const Button btns[] = { { "A", KEY_A }, { "B", KEY_B } };
        chrome_bar(btns, 2);
    } else if (s_prompt_bar == 'n') {
        static const Button btns[] = {
            { "1", KEY_ONE },   { "2", KEY_TWO }, { "3", KEY_THREE },
            { "4", KEY_FOUR }, { "5", KEY_FIVE },
        };
        chrome_bar(btns, s_prompt_max);
    }
}

#if defined(__EMSCRIPTEN__)
// Full overworld command drawer (3x4 grid): every remaining original King's
// Bounty command accessible in one tap, auto-closing on selection.
static void chrome_command_drawer(bool portrait) {
    static const Button cmds[12] = {
        { "Search", KEY_S }, { "Hero",  KEY_V }, { "Puzzle", KEY_P }, { "Contr", KEY_I },
        { "Fly",    KEY_F }, { "Land",  KEY_L }, { "Sail",   KEY_N }, { "Week",  KEY_W },
        { "Dism",   KEY_D }, { "Ctrl",  KEY_C }, { "Help",   KEY_O }, { "Close", TOUCH_KEY_TOGGLE_MORE },
    };
    int win_w = frame_host_window_width(), win_h = frame_host_window_height();
    int gx, gy, gw, gh;
    present_last_dst(&gx, &gy, &gw, &gh);
    int u = touch_unit();
    int gap = u / 6;

    int cols = 4, rows = 3;
    int margin_x = portrait ? win_w / 18 : win_w / 8;
    int avail_w = win_w - 2 * margin_x;
    int bw = (avail_w - (cols - 1) * gap) / cols;
    int bh = portrait ? (u * 11 / 10) : u;
    int grid_h = rows * bh + (rows - 1) * gap;

    int y0;
    if (portrait) {
        y0 = s_bar_bottom + gap;
        if (y0 < gy + gh + gap * 2) y0 = gy + gh + gap * 2;
        if (y0 + grid_h > win_h - gap) {
            bh = (win_h - y0 - gap - (rows - 1) * gap) / rows;
            if (bh < 32) bh = 32;
            grid_h = rows * bh + (rows - 1) * gap;
        }
    } else {
        // Landscape overlay: dim panel centered on screen so every command
        // (including Save/Map/Army/Magic) is reachable in landscape too.
        int pad = gap * 2;
        int panel_w = avail_w + 2 * pad;
        int panel_h = grid_h + bh + gap + 2 * pad;
        int px = (win_w - panel_w) / 2;
        int py = (win_h - panel_h) / 2;
        if (py < gap) py = gap;
        gfx_rect_rounded(px, py, panel_w, panel_h, 0.08f, 6, (Color){ 14, 16, 22, 235 });
        gfx_rect_rounded_lines(px, py, panel_w, panel_h, 0.08f, 6, (Color){ 115, 120, 145, 255 });
        // Top row in landscape drawer: the 4 quick commands (Map/Army/Magic/Save)
        static const Button quick[4] = {
            { "Map", KEY_M }, { "Army", KEY_A }, { "Magic", KEY_U }, { "Save", KEY_Q },
        };
        int qy = py + pad;
        for (int c = 0; c < 4; c++) {
            web_button(margin_x + c * (bw + gap), qy, bw, bh,
                       quick[c].label, quick[c].key, false, 1);
        }
        y0 = qy + bh + gap;
    }

    for (int i = 0; i < 12; i++) {
        int r = i / cols, c = i % cols;
        int tone = (i == 11) ? 2 : (i == 0) ? 1 : 0;
        web_button(margin_x + c * (bw + gap), y0 + r * (bh + gap),
                   bw, bh, cmds[i].label, cmds[i].key, false, tone);
    }
    int bottom = y0 + grid_h + gap;
    if (bottom > s_bar_bottom) s_bar_bottom = bottom;
}

// Portrait contextual bar directly below the game frame:
//   - Overworld: 5 quick buttons (Map, Army, Magic, Save, More)
//   - Class select: Load Saved Game button (L)
static void chrome_context_strip(void) {
    int win_w = frame_host_window_width(), win_h = frame_host_window_height();
    int gx, gy, gw, gh;
    present_last_dst(&gx, &gy, &gw, &gh);
    int u = touch_unit();
    int gap = u / 6;

    if (win_h > win_w) {
        int margin_x = win_w / 18;
        int y0 = gy + gh + gap * 2;
        if (s_bar_bottom > y0) y0 = s_bar_bottom;

        if (s_chrome & TOUCH_CHROME_OVERWORLD) {
            static const Button quick[5] = {
                { "Map",   KEY_M },
                { "Army",  KEY_A },
                { "Magic", KEY_U },
                { "Save",  KEY_Q },
                { "More",  TOUCH_KEY_TOGGLE_MORE },
            };
            int avail_w = win_w - 2 * margin_x;
            int bw = (avail_w - 4 * gap) / 5;
            int bh = u * 95 / 100;
            for (int i = 0; i < 5; i++) {
                int tone = (i == 4 && s_more_open) ? 1 : 0;
                web_button(margin_x + i * (bw + gap), y0, bw, bh,
                           quick[i].label, quick[i].key, false, tone);
            }
            s_bar_bottom = y0 + bh + gap;
            if (s_more_open) chrome_command_drawer(true);
            return;
        }
        if (s_chrome & TOUCH_CHROME_CLASS_SEL) {
            int bw = (win_w - 2 * margin_x) * 60 / 100;
            int bh = u;
            int x0 = (win_w - bw) / 2;
            web_button(x0, y0, bw, bh, "Load Saved Game", KEY_L, false, 1);
            s_bar_bottom = y0 + bh + gap;
            return;
        }
    } else {
        // Landscape: place unobtrusive Menu / Load button in the bottom-left
        // black margin (never covering the game screen).
        int bw = u * 3 / 2;
        int y = win_h - u - gap;
        if ((s_chrome & TOUCH_CHROME_OVERWORLD) && gx >= bw + 2 * gap) {
            web_button(gap, y, bw, u, s_more_open ? "Close" : "Menu",
                       TOUCH_KEY_TOGGLE_MORE, false, s_more_open ? 2 : 0);
            if (s_more_open) chrome_command_drawer(false);
        } else if ((s_chrome & TOUCH_CHROME_CLASS_SEL) && gx >= bw + 2 * gap) {
            web_button(gap, y, bw, u, "Load", KEY_L, false, 1);
        }
    }
}

// Draw a directional triangle centered at (cx, cy) pointing along unit vector (ux, uy).
// Uses CCW winding in screen coordinates (+y down) for raylib DrawTriangle.
static void draw_dir_tri(float cx, float cy, float ux, float uy, float sz, Color fg) {
    Vector2 tip = { cx + ux * sz, cy + uy * sz };
    Vector2 v2  = { cx - ux * sz + uy * sz, cy - uy * sz - ux * sz };
    Vector2 v3  = { cx - ux * sz - uy * sz, cy - uy * sz + ux * sz };
    gfx_triangle(tip, v2, v3, fg);
}

static void draw_gamepad_dpad(int pad_x, int pad_y, int pad_sz, bool eight_way) {
    int cx = pad_x + pad_sz / 2;
    int cy = pad_y + pad_sz / 2;
    int r  = pad_sz / 2;

    s_dpad_geom.present   = true;
    s_dpad_geom.eight_way = eight_way;
    s_dpad_geom.cx        = cx;
    s_dpad_geom.cy        = cy;
    s_dpad_geom.r         = r;

    int vis_dx = 0, vis_dy = 0;
    int tx, ty;
    if (s_dpad_active && input_touch_down(&tx, &ty)) {
        dpad_eval(&s_dpad_geom, tx, ty, &vis_dx, &vis_dy);
    }
    bool diag_hot = (vis_dx != 0 && vis_dy != 0);

    // Outer circular dish / rim.
    gfx_circle(cx, cy, (float)(r + 2), (Color){ 95, 102, 128, 220 });
    gfx_circle(cx, cy, (float)r, (Color){ 20, 22, 30, 235 });

    // Inter-cardinal diagonal pads (shown on 8-way screens: overworld & combat).
    if (eight_way) {
        static const int dxs[4] = { -1, 1, -1, 1 };
        static const int dys[4] = { -1, -1, 1, 1 };
        int diag_off = r * 54 / 100;
        float diag_r = (float)(r * 19 / 100);
        float cs     = (float)(r * 8 / 100);
        for (int i = 0; i < 4; i++) {
            int dx = dxs[i], dy = dys[i];
            int qx = cx + dx * diag_off;
            int qy = cy + dy * diag_off;
            bool hot = (vis_dx == dx && vis_dy == dy);
            Color qbg = hot ? (Color){ 195, 162, 72, 240 } : (Color){ 36, 40, 52, 200 };
            Color qfg = hot ? (Color){ 255, 250, 225, 255 } : (Color){ 145, 152, 178, 220 };
            gfx_circle(qx, qy, diag_r, qbg);
            // Right-triangle pointing cleanly into the (dx, dy) corner.
            float fx = (float)qx, fy = (float)qy;
            Vector2 tip = { fx + dx * cs, fy + dy * cs };
            Vector2 v2  = { fx + dx * cs, fy - dy * cs };
            Vector2 v3  = { fx - dx * cs, fy + dy * cs };
            if (dx * dy > 0) gfx_triangle(tip, v2, v3, qfg);
            else             gfx_triangle(tip, v3, v2, qfg);
        }
    }

    // Unified cross arms.
    int arm = pad_sz * 34 / 100;
    int ext = pad_sz * 44 / 100;
    int half_arm = arm / 2;
    Color base_bg = (Color){ 40, 44, 56, 242 };
    Color base_bdr = (Color){ 122, 128, 155, 255 };
    Color card_bg = (Color){ 74, 86, 118, 250 };
    Color diag_arm_bg = (Color){ 96, 86, 62, 245 };
    Color arrow_idle = (Color){ 224, 228, 240, 255 };
    Color arrow_hot = (Color){ 255, 255, 255, 255 };
    Color arrow_diag = (Color){ 255, 232, 160, 255 };

    // Base cross outline + fill.
    gfx_rect_rounded(cx - half_arm - 1, cy - ext - 1, arm + 2, 2 * ext + 2, 0.16f, 6, base_bdr);
    gfx_rect_rounded(cx - ext - 1, cy - half_arm - 1, 2 * ext + 2, arm + 2, 0.16f, 6, base_bdr);
    gfx_rect_rounded(cx - half_arm, cy - ext, arm, 2 * ext, 0.16f, 6, base_bg);
    gfx_rect_rounded(cx - ext, cy - half_arm, 2 * ext, arm, 0.16f, 6, base_bg);

    // Per-arm highlight fills.
    bool up_hot    = (vis_dy == -1);
    bool down_hot  = (vis_dy == 1);
    bool left_hot  = (vis_dx == -1);
    bool right_hot = (vis_dx == 1);
    int cap_len = ext - half_arm;
    if (up_hot)    gfx_rect_rounded(cx - half_arm + 1, cy - ext + 1, arm - 2, cap_len, 0.18f, 4, diag_hot ? diag_arm_bg : card_bg);
    if (down_hot)  gfx_rect_rounded(cx - half_arm + 1, cy + half_arm - 1, arm - 2, cap_len, 0.18f, 4, diag_hot ? diag_arm_bg : card_bg);
    if (left_hot)  gfx_rect_rounded(cx - ext + 1, cy - half_arm + 1, cap_len, arm - 2, 0.18f, 4, diag_hot ? diag_arm_bg : card_bg);
    if (right_hot) gfx_rect_rounded(cx + half_arm - 1, cy - half_arm + 1, cap_len, arm - 2, 0.18f, 4, diag_hot ? diag_arm_bg : card_bg);

    // Directional triangles.
    float c_off = (float)(ext * 66 / 100);
    float c_sz  = (float)(arm * 22 / 100);
    draw_dir_tri((float)cx, (float)cy - c_off,  0.0f, -1.0f, c_sz, up_hot    ? (diag_hot ? arrow_diag : arrow_hot) : arrow_idle);
    draw_dir_tri((float)cx, (float)cy + c_off,  0.0f,  1.0f, c_sz, down_hot  ? (diag_hot ? arrow_diag : arrow_hot) : arrow_idle);
    draw_dir_tri((float)cx - c_off, (float)cy, -1.0f,  0.0f, c_sz, left_hot  ? (diag_hot ? arrow_diag : arrow_hot) : arrow_idle);
    draw_dir_tri((float)cx + c_off, (float)cy,  1.0f,  0.0f, c_sz, right_hot ? (diag_hot ? arrow_diag : arrow_hot) : arrow_idle);

    // Center thumb dimple.
    gfx_circle(cx, cy, (float)(arm * 32 / 100), (Color){ 24, 26, 34, 225 });
    gfx_circle(cx, cy, (float)(arm * 22 / 100), (Color){ 16, 18, 25, 220 });
}

// Portrait mobile web primary handheld deck:
//   Left  : Unified gamepad-style D-pad (8-way in overworld/combat, 4-way in menus,
//           with continuous hold-and-slide movement)
//   Right : ENTER (primary) stacked above ESC (back/cancel)
// Hidden while keyboard, digits, or the More command drawer are open.
static void chrome_portrait_pad(void) {
    if (s_chrome & (TOUCH_CHROME_KEYBOARD | TOUCH_CHROME_DIGITS)) return;
    if (s_more_open) return;
    int win_w = frame_host_window_width(), win_h = frame_host_window_height();
    if (win_h <= win_w) return;

    int gx, gy, gw, gh;
    present_last_dst(&gx, &gy, &gw, &gh);
    int u = touch_unit();
    int gap = u / 6;

    int zone_top = gy + gh + gap * 2;
    if (s_bar_bottom > zone_top) zone_top = s_bar_bottom + gap;
    int margin_x = win_w / 18;
    int margin_b = u * 3 / 4;
    int zone_bot = win_h - margin_b;
    int zone_h   = zone_bot - zone_top;
    if (zone_h < u * 2) return;

    int btn = u * 13 / 10;
    int pgap = btn / 10;
    int pad_sz = 3 * btn + 2 * pgap;
    if (pad_sz > zone_h) {
        btn = (zone_h * 10) / 32;
        pgap = btn / 10;
        pad_sz = 3 * btn + 2 * pgap;
    }
    int max_dpad = (win_w - 2 * margin_x) * 52 / 100;
    if (pad_sz > max_dpad) {
        btn = (max_dpad * 10) / 32;
        pgap = btn / 10;
        pad_sz = 3 * btn + 2 * pgap;
    }
    if (btn < 32) return;

    int pad_x = margin_x;
    int pad_y = zone_top;
    if (pad_y < zone_top) pad_y = zone_top;
    if (pad_y + pad_sz > zone_bot) pad_y = zone_bot - pad_sz;

    bool eight_way = (s_chrome & (TOUCH_CHROME_OVERWORLD | TOUCH_CHROME_COMBAT)) != 0;
    draw_gamepad_dpad(pad_x, pad_y, pad_sz, eight_way);

    // Right column: ENTER on top, ESC cleanly below it (both aligned with D-pad).
    int right_avail = win_w - margin_x - (pad_x + pad_sz) - margin_x;
    int aw = btn * 19 / 10;
    if (aw > right_avail) aw = right_avail;
    if (aw >= btn) {
        int ax = win_w - margin_x - aw;
        int agap = pgap * 2;
        int enter_h = (pad_sz - agap) * 56 / 100;
        int esc_h   = pad_sz - agap - enter_h;
        web_button(ax, pad_y, aw, enter_h, "ENTER", KEY_ENTER, false, 1);
        int esc_tone = (s_chrome & TOUCH_CHROME_BACK) ? 2 : 3;
        web_button(ax, pad_y + enter_h + agap, aw, esc_h, "ESC", KEY_ESCAPE, false, esc_tone);
    }
}
#endif

void touch_draw_chrome(void) {
    if (!input_touch_active()) return;
    // MODERN DRAWS NONE OF THIS. Every one of these is a window-pixel button
    // whose label goes through gfx_label, which is an empty stub on iOS: the
    // bars, the corner and the keyboard were blank boxes on the device.
    // Modern answers a finger with the screens themselves -- the band, the
    // rail, the rows, the letter grid -- all drawn in the buffer with the
    // pack's own font. Legacy keeps every one: it has no such screens.
    if (CL_IS_MODERN) return;
#if !defined(__EMSCRIPTEN__)
    if (!s_chrome && !s_prompt_bar) return;
#else
    s_bar_bottom = 0;
    if (!(s_chrome & TOUCH_CHROME_OVERWORLD)) s_more_open = false;
#endif

    if (s_chrome & TOUCH_CHROME_COMBAT) {
        static const Button btns[] = {
            { "Wait", KEY_SPACE }, { "Pass", KEY_KP_5 },
            { "Shot", KEY_S },     { "Fly",  KEY_F },
            { "Cast", KEY_U },     { "Give", KEY_G },
            { "Ctrl", KEY_C },     { "Opts", KEY_O },
        };
        chrome_bar(btns, (int)(sizeof btns / sizeof btns[0]));
    }
    if (s_chrome & TOUCH_CHROME_DIGITS)   chrome_digits();
    if (s_chrome & TOUCH_CHROME_KEYBOARD) chrome_keyboard();
    chrome_prompt_bar();
    chrome_corner();
#if defined(__EMSCRIPTEN__)
    chrome_context_strip();
    chrome_portrait_pad();
#endif
}
