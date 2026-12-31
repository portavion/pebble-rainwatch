#include <pebble.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "splash.h"

#define SLOT_COUNT 9
#define NOW_INDEX 4
#define RADAR_PX 200
#define RADAR_PIXELS (RADAR_PX * RADAR_PX)
#define FOOTER_PX 28
#define MAX_BLOB_BYTES 36000
#define INBOX_TARGET 4800
#define OUTBOX_SIZE 256
#define PLAY_STEP_MS 450
#define PLAY_END_PAUSE_MS 950
#define PLAY_MAX_MS 90000
#define LONG_CLICK_MS 500
#define ZOOM_MIN 1
#define ZOOM_MAX 15
#define ZOOM_DEFAULT 9
#define ZOOM_PERSIST_KEY 0x525A4F4D

static const int16_t SLOT_OFFSETS[SLOT_COUNT] = {
  -60, -45, -30, -15, 0, 15, 30, 45, 60
};

// Matches RAIN[0..5] in src/pkjs/png.js in native Pebble GColor8 ARGB8 encoding.
static const uint8_t RAIN_ARGB[7] = {
  0x00,
  0xEF, // #AAFFFF light cyan
  0xCB, // #00AAFF vivid cerulean
  0xC6, // #0055AA cobalt blue
  0xFC, // #FFFF00 yellow
  0xF8, // #FFAA00 orange
  0xE0  // #AA0000 dark red
};

typedef enum {
  SLOT_EMPTY = 0,
  SLOT_LOADING,
  SLOT_READY,
  SLOT_GAP
} SlotState;

typedef enum {
  ERR_NONE = 0,
  ERR_NO_GPS,
  ERR_NO_RADAR,
  ERR_TIMEOUT
} GlobalError;

typedef struct {
  uint8_t *rle;
  int rle_len;
  uint32_t rain_px;
  time_t frame_time;
  SlotState state;
} SlotData;

typedef struct {
  uint8_t *buf;
  int total_size;
  int bytes_written;
  uint32_t session_id;
  bool active;
  bool is_map;
  int slot;
} RecvState;

static Window *s_window;
static int s_radar_px = RADAR_PX;
static bool s_is_round;
static BitmapLayer *s_map_layer;
static Layer *s_rain_layer;
static Layer *s_cross_layer;
static Layer *s_status_layer;
static Layer *s_footer_layer;

static GBitmap *s_map_bitmap;
static SlotData s_slots[SLOT_COUNT];
static RecvState s_recv;

static int s_cursor = NOW_INDEX;
static uint32_t s_request_id;
static uint32_t s_session_id;
static time_t s_origin;
static bool s_js_ready;
static bool s_bt_connected = true;
static bool s_refreshing;
static GlobalError s_global_err = ERR_NONE;

static bool s_pending_want;
static bool s_pending_refresh;
static bool s_pending_zoom;
static bool s_zoom_mode;
static int s_zoom = ZOOM_DEFAULT;
static int s_zoom_inflight;
static int s_outbox_retries;
static AppTimer *s_outbox_timer;
static int s_watchdog_retries;
static AppTimer *s_watchdog_timer;
static bool s_fast_comm;
static AppTimer *s_sniff_timer;
static bool s_playing;
static AppTimer *s_play_timer;
static uint32_t s_play_elapsed_ms;
static GPoint s_play_pts[3] = {{6, 11}, {14, 16}, {6, 21}};
static GPath *s_play_icon_path;

static void mark_ui_dirty(void) {
  if (s_rain_layer) {
    layer_mark_dirty(s_rain_layer);
  }
  if (s_status_layer) {
    layer_mark_dirty(s_status_layer);
  }
  if (s_footer_layer) {
    layer_mark_dirty(s_footer_layer);
  }
}

static void cancel_timer(AppTimer **timer) {
  if (*timer) {
    app_timer_cancel(*timer);
    *timer = NULL;
  }
}

static bool all_slots_settled(void) {
  int i;
  for (i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].state != SLOT_READY && s_slots[i].state != SLOT_GAP) {
      return false;
    }
  }
  return true;
}

static void sniff_relax_cb(void *context) {
  (void)context;
  s_sniff_timer = NULL;
  if (s_fast_comm) {
    s_fast_comm = false;
    app_comm_set_sniff_interval(SNIFF_INTERVAL_NORMAL);
  }
}

static void set_fast_comm(bool fast) {
  if (fast) {
    if (!s_fast_comm) {
      s_fast_comm = true;
      app_comm_set_sniff_interval(SNIFF_INTERVAL_REDUCED);
    }
    cancel_timer(&s_sniff_timer);
    s_sniff_timer = app_timer_register(10000, sniff_relax_cb, NULL);
  } else {
    cancel_timer(&s_sniff_timer);
    if (s_fast_comm) {
      s_fast_comm = false;
      app_comm_set_sniff_interval(SNIFF_INTERVAL_NORMAL);
    }
  }
}

static void maybe_relax_comm(void) {
  if (s_fast_comm && s_map_bitmap && all_slots_settled()) {
    set_fast_comm(false);
  }
}

static void maybe_finish_splash(void) {
  SlotState st = s_slots[s_cursor].state;
  if (s_map_bitmap && (st == SLOT_READY || st == SLOT_GAP)) {
    splash_notify_ready();
  }
}

static void free_recv(void) {
  if (s_recv.buf) {
    free(s_recv.buf);
    s_recv.buf = NULL;
  }
  s_recv.total_size = 0;
  s_recv.bytes_written = 0;
  s_recv.active = false;
  s_recv.is_map = false;
  s_recv.slot = -1;
}

static void free_slot(int slot) {
  if (slot < 0 || slot >= SLOT_COUNT) {
    return;
  }
  if (s_slots[slot].rle) {
    free(s_slots[slot].rle);
    s_slots[slot].rle = NULL;
  }
  s_slots[slot].rle_len = 0;
  s_slots[slot].rain_px = 0;
  s_slots[slot].frame_time = 0;
  s_slots[slot].state = SLOT_EMPTY;
}

static void clear_all_slots(void) {
  int i;
  for (i = 0; i < SLOT_COUNT; i++) {
    free_slot(i);
  }
}

static void drop_map(void) {
  if (s_map_layer) {
    bitmap_layer_set_bitmap(s_map_layer, NULL);
  }
  if (s_map_bitmap) {
    gbitmap_destroy(s_map_bitmap);
    s_map_bitmap = NULL;
  }
}

static int evict_farthest_slot(int keep_slot) {
  int best = -1;
  int best_dist = -1;
  int i;
  for (i = 0; i < SLOT_COUNT; i++) {
    if (i == s_cursor || i == keep_slot || !s_slots[i].rle) {
      continue;
    }
    int d = i > s_cursor ? i - s_cursor : s_cursor - i;
    if (d > best_dist) {
      best_dist = d;
      best = i;
    }
  }
  if (best >= 0) {
    free_slot(best);
  }
  return best;
}

static uint8_t *alloc_with_evict(size_t bytes, int keep_slot) {
  uint8_t *p = malloc(bytes);
  while (!p && evict_farthest_slot(keep_slot) >= 0) {
    p = malloc(bytes);
  }
  return p;
}

static void send_request_now(void);

static int clamp_zoom(int z) {
  if (z < ZOOM_MIN) {
    return ZOOM_MIN;
  }
  if (z > ZOOM_MAX) {
    return ZOOM_MAX;
  }
  return z;
}

static void apply_remote_zoom(int z) {
  z = clamp_zoom(z);
  if (z != s_zoom) {
    s_zoom = z;
    persist_write_int(ZOOM_PERSIST_KEY, s_zoom);
    mark_ui_dirty();
  }
}

static void set_user_zoom(int z) {
  z = clamp_zoom(z);
  if (z == s_zoom) {
    return;
  }
  s_zoom = z;
  persist_write_int(ZOOM_PERSIST_KEY, s_zoom);
  s_pending_zoom = true;
  s_pending_want = true;
  s_outbox_retries = 0;
  send_request_now();
  mark_ui_dirty();
}

static void outbox_retry_cb(void *context) {
  (void)context;
  s_outbox_timer = NULL;
  if ((s_pending_want || s_pending_zoom) && s_bt_connected) {
    send_request_now();
  }
}

static void schedule_outbox_retry(void) {
  static const uint32_t DELAYS[5] = {250, 500, 800, 1200, 1800};
  if (s_outbox_retries >= 5 || !s_bt_connected) {
    return;
  }
  cancel_timer(&s_outbox_timer);
  s_outbox_timer = app_timer_register(DELAYS[s_outbox_retries++], outbox_retry_cb, NULL);
}

static void start_watchdog(uint32_t ms);

static void watchdog_cb(void *context) {
  (void)context;
  s_watchdog_timer = NULL;
  if (!s_bt_connected) {
    return;
  }
  if (!s_js_ready) {
    if (s_watchdog_retries < 5) {
      s_watchdog_retries++;
      s_pending_want = true;
      s_outbox_retries = 0;
      send_request_now();
      start_watchdog(2500);
    } else {
      s_global_err = ERR_TIMEOUT;
      splash_dismiss_now();
      mark_ui_dirty();
    }
    return;
  }
  if (s_slots[s_cursor].state == SLOT_LOADING || s_refreshing) {
    if (s_watchdog_retries < 2) {
      s_watchdog_retries++;
      s_request_id++;
      s_pending_want = true;
      s_outbox_retries = 0;
      send_request_now();
      start_watchdog(7000);
    } else {
      s_refreshing = false;
      if (s_slots[s_cursor].state == SLOT_LOADING) {
        s_slots[s_cursor].state = SLOT_EMPTY;
      }
      s_global_err = ERR_TIMEOUT;
      splash_dismiss_now();
      mark_ui_dirty();
    }
  }
}

static void start_watchdog(uint32_t ms) {
  cancel_timer(&s_watchdog_timer);
  s_watchdog_timer = app_timer_register(ms, watchdog_cb, NULL);
}

static void send_request_now(void) {
  DictionaryIterator *iter;
  if (!s_bt_connected) {
    return;
  }
  AppMessageResult res = app_message_outbox_begin(&iter);
  if (res != APP_MSG_OK) {
    schedule_outbox_retry();
    return;
  }
  dict_write_int32(iter, MESSAGE_KEY_SlotWanted, s_cursor);
  dict_write_uint32(iter, MESSAGE_KEY_RequestId, s_request_id);
  dict_write_int32(iter, MESSAGE_KEY_Slot, s_cursor);
  if (s_pending_zoom) {
    dict_write_int32(iter, MESSAGE_KEY_Zoom, s_zoom);
  }
  if (s_pending_refresh) {
    dict_write_uint32(iter, MESSAGE_KEY_Refresh, 1);
  }
  if (!s_map_bitmap) {
    dict_write_uint32(iter, MESSAGE_KEY_IsMap, 1);
  }
  s_zoom_inflight = s_pending_zoom ? s_zoom : 0;
  res = app_message_outbox_send();
  if (res != APP_MSG_OK) {
    schedule_outbox_retry();
  }
}

static void request_current_slot(bool refresh) {
  set_fast_comm(true);
  s_request_id++;
  s_global_err = ERR_NONE;
  s_pending_want = true;
  s_pending_refresh = refresh;
  s_outbox_retries = 0;
  s_watchdog_retries = 0;
  if (refresh) {
    s_refreshing = true;
    clear_all_slots();
  }
  if (s_slots[s_cursor].state != SLOT_READY) {
    s_slots[s_cursor].state = SLOT_LOADING;
  }
  mark_ui_dirty();
  send_request_now();
  start_watchdog(8000);
}

static void go_cursor(int next) {
  s_cursor = next;
  s_global_err = ERR_NONE;
  if (s_slots[s_cursor].state == SLOT_READY) {
    s_refreshing = false;
    cancel_timer(&s_watchdog_timer);
    mark_ui_dirty();
    return;
  }
  if (s_slots[s_cursor].state == SLOT_GAP) {
    cancel_timer(&s_watchdog_timer);
    mark_ui_dirty();
    return;
  }
  request_current_slot(false);
}

static void step_cursor(int dir) {
  int next = s_cursor + dir;
  if (next < 0) {
    next = 0;
  }
  if (next >= SLOT_COUNT) {
    next = SLOT_COUNT - 1;
  }
  if (next == s_cursor) {
    return;
  }
  go_cursor(next);
}

static int find_first_ready_slot(void) {
  int i;
  for (i = 0; i < SLOT_COUNT; i++) {
    if (s_slots[i].state == SLOT_READY) {
      return i;
    }
  }
  return -1;
}

static int find_next_ready_slot(int after) {
  int i;
  for (i = after + 1; i < SLOT_COUNT; i++) {
    if (s_slots[i].state == SLOT_READY) {
      return i;
    }
  }
  for (i = 0; i < after; i++) {
    if (s_slots[i].state == SLOT_READY) {
      return i;
    }
  }
  return -1;
}

static bool is_last_ready_slot(int slot) {
  int i;
  for (i = slot + 1; i < SLOT_COUNT; i++) {
    if (s_slots[i].state == SLOT_READY) {
      return false;
    }
  }
  return true;
}

static void stop_playback(void) {
  cancel_timer(&s_play_timer);
  if (s_playing) {
    s_playing = false;
    s_play_elapsed_ms = 0;
    mark_ui_dirty();
  }
}

static void play_tick_cb(void *context) {
  (void)context;
  s_play_timer = NULL;
  if (!s_playing) {
    return;
  }
  if (s_play_elapsed_ms >= PLAY_MAX_MS) {
    stop_playback();
    return;
  }
  int next = find_next_ready_slot(s_cursor);
  if (next >= 0) {
    s_cursor = next;
    s_global_err = ERR_NONE;
    mark_ui_dirty();
  }
  uint32_t delay = (next >= 0 && is_last_ready_slot(next)) ? PLAY_END_PAUSE_MS : PLAY_STEP_MS;
  s_play_elapsed_ms += delay;
  s_play_timer = app_timer_register(delay, play_tick_cb, NULL);
}

static void start_playback(void) {
  if (!s_map_bitmap || s_refreshing) {
    return;
  }
  int first = find_first_ready_slot();
  if (first < 0) {
    return;
  }
  s_playing = true;
  s_play_elapsed_ms = 0;
  s_global_err = ERR_NONE;
  cancel_timer(&s_watchdog_timer);
  s_cursor = first;
  mark_ui_dirty();
  uint32_t delay = is_last_ready_slot(s_cursor) ? PLAY_END_PAUSE_MS : PLAY_STEP_MS;
  s_play_elapsed_ms += delay;
  cancel_timer(&s_play_timer);
  s_play_timer = app_timer_register(delay, play_tick_cb, NULL);
}

static void up_click(ClickRecognizerRef recognizer, void *context) {
  (void)recognizer;
  (void)context;
  if (s_zoom_mode) {
    set_user_zoom(s_zoom + 1);
    return;
  }
  stop_playback();
  step_cursor(1);
}

static void down_click(ClickRecognizerRef recognizer, void *context) {
  (void)recognizer;
  (void)context;
  if (s_zoom_mode) {
    set_user_zoom(s_zoom - 1);
    return;
  }
  stop_playback();
  step_cursor(-1);
}

static void select_click(ClickRecognizerRef recognizer, void *context) {
  (void)recognizer;
  (void)context;
  if (s_zoom_mode) {
    s_zoom_mode = false;
    mark_ui_dirty();
    return;
  }
  if (s_playing) {
    stop_playback();
    return;
  }
  if (s_global_err != ERR_NONE || s_slots[s_cursor].state == SLOT_GAP) {
    request_current_slot(true);
    return;
  }
  if (s_cursor == NOW_INDEX) {
    request_current_slot(true);
    return;
  }
  go_cursor(NOW_INDEX);
}

static void select_long_click(ClickRecognizerRef recognizer, void *context) {
  (void)recognizer;
  (void)context;
  if (s_zoom_mode) {
    s_zoom_mode = false;
    mark_ui_dirty();
    return;
  }
  if (s_playing) {
    // Another long press while the animation is running switches to zoom mode.
    stop_playback();
    s_zoom_mode = true;
    mark_ui_dirty();
    return;
  }
  start_playback();
}

static void click_config(void *context) {
  window_single_click_subscribe(BUTTON_ID_UP, up_click);
  window_single_click_subscribe(BUTTON_ID_DOWN, down_click);
  window_single_click_subscribe(BUTTON_ID_SELECT, select_click);
  window_long_click_subscribe(BUTTON_ID_SELECT, LONG_CLICK_MS, select_long_click, NULL);
}

static int slot_from(DictionaryIterator *iter) {
  Tuple *slot_t = dict_find(iter, MESSAGE_KEY_Slot);
  int slot = slot_t ? (int)slot_t->value->int32 : s_cursor;
  if (slot < 0 || slot >= SLOT_COUNT) {
    return s_cursor;
  }
  return slot;
}

static void apply_completed_map(void) {
  if (!s_recv.buf || s_recv.total_size <= 0) {
    free_recv();
    return;
  }
  // Free previous basemap before decoding new one to minimize peak heap usage.
  drop_map();
  GBitmap *bmp = gbitmap_create_from_png_data(s_recv.buf, (size_t)s_recv.total_size);
  if (!bmp) {
    // Evict cached rain slots if heap was tight and retry decode once.
    while (evict_farthest_slot(s_cursor) >= 0) {
      bmp = gbitmap_create_from_png_data(s_recv.buf, (size_t)s_recv.total_size);
      if (bmp) {
        break;
      }
    }
  }
  free_recv();
  if (!bmp) {
    return;
  }
  GRect b = gbitmap_get_bounds(bmp);
  if (b.size.w <= 0 || b.size.h <= 0) {
    gbitmap_destroy(bmp);
    return;
  }
  s_map_bitmap = bmp;
  bitmap_layer_set_bitmap(s_map_layer, s_map_bitmap);
  maybe_finish_splash();
  maybe_relax_comm();
  mark_ui_dirty();
}

static void apply_completed_slot(int slot, time_t ft, uint32_t rain_px) {
  if (slot < 0 || slot >= SLOT_COUNT) {
    free_recv();
    return;
  }
  if (s_slots[slot].rle) {
    free(s_slots[slot].rle);
    s_slots[slot].rle = NULL;
  }
  s_slots[slot].rle = s_recv.buf;
  s_slots[slot].rle_len = s_recv.total_size;
  s_slots[slot].rain_px = rain_px;
  if (ft > 0) {
    s_slots[slot].frame_time = ft;
  } else if (s_origin > 0) {
    s_slots[slot].frame_time = s_origin + SLOT_OFFSETS[slot] * 60;
  }
  s_slots[slot].state = SLOT_READY;
  // Ownership of s_recv.buf transferred to s_slots[slot].rle.
  s_recv.buf = NULL;
  s_recv.total_size = 0;
  s_recv.bytes_written = 0;
  s_recv.active = false;
  s_recv.is_map = false;
  s_recv.slot = -1;

  if (slot == s_cursor) {
    s_refreshing = false;
    s_global_err = ERR_NONE;
    cancel_timer(&s_watchdog_timer);
  }
  maybe_finish_splash();
  maybe_relax_comm();
  mark_ui_dirty();
}

static void inbox_received(DictionaryIterator *iter, void *context) {
  (void)context;

  Tuple *sid_t = dict_find(iter, MESSAGE_KEY_SessionId);
  uint32_t sid = sid_t ? sid_t->value->uint32 : 0;
  if (sid > 0 && sid < s_session_id) {
    return;
  }
  if (sid > s_session_id) {
    s_session_id = sid;
  }

  Tuple *zoom_t = dict_find(iter, MESSAGE_KEY_Zoom);
  if (zoom_t) {
    apply_remote_zoom((int)zoom_t->value->int32);
  }

  Tuple *ready = dict_find(iter, MESSAGE_KEY_JSReady);
  if (ready) {
    s_js_ready = true;
    s_global_err = ERR_NONE;
    s_watchdog_retries = 0;
    // Phone proactively streams basemap + NOW slot on boot; only bounce SlotWanted
    // if the user already stepped away from NOW before JS came up.
    if (s_cursor != NOW_INDEX && s_slots[s_cursor].state != SLOT_READY) {
      request_current_slot(false);
    } else if (s_slots[s_cursor].state != SLOT_READY) {
      start_watchdog(6000);
    }
    mark_ui_dirty();
  }

  // Any valid message from phone JS proves JS is alive.
  if (!s_js_ready) {
    s_js_ready = true;
    s_watchdog_retries = 0;
  }

  Tuple *reset_t = dict_find(iter, MESSAGE_KEY_Reset);
  if (reset_t) {
    int32_t mode = reset_t->value->int32;
    stop_playback();
    free_recv();
    clear_all_slots();
    if (mode >= 2) {
      drop_map();
    }
    s_slots[s_cursor].state = SLOT_LOADING;
    s_global_err = ERR_NONE;
    mark_ui_dirty();
    start_watchdog(8000);
    return;
  }

  Tuple *origin = dict_find(iter, MESSAGE_KEY_Origin);
  if (origin && origin->value->uint32 > 0) {
    s_origin = (time_t)origin->value->uint32;
  }

  Tuple *status = dict_find(iter, MESSAGE_KEY_Status);
  if (status) {
    int32_t code = status->value->int32;
    int slot = slot_from(iter);
    if (code == 0) {
      s_global_err = ERR_NONE;
      mark_ui_dirty();
    } else if (code == 1) {
      s_refreshing = false;
      s_global_err = ERR_NO_GPS;
      cancel_timer(&s_watchdog_timer);
      splash_dismiss_now();
      mark_ui_dirty();
    } else if (code == 2) {
      s_refreshing = false;
      s_global_err = ERR_NO_RADAR;
      cancel_timer(&s_watchdog_timer);
      splash_dismiss_now();
      mark_ui_dirty();
    } else if (code == 3) {
      if (slot >= 0 && slot < SLOT_COUNT && s_slots[slot].state != SLOT_READY) {
        s_slots[slot].state = SLOT_GAP;
        if (slot == s_cursor) {
          s_refreshing = false;
          cancel_timer(&s_watchdog_timer);
        }
        maybe_finish_splash();
        maybe_relax_comm();
        mark_ui_dirty();
      }
    }
  }

  Tuple *is_map_t = dict_find(iter, MESSAGE_KEY_IsMap);
  bool is_map = is_map_t && is_map_t->value->int32 != 0;
  int slot = is_map ? -1 : slot_from(iter);

  // Note: Do NOT return early between DataLength, DataChunk, and Complete!
  // Small frames (0-byte dry frames and <=3800B rainy frames) pack all three
  // into a single AppMessage for 1-round-trip delivery.
  Tuple *len_t = dict_find(iter, MESSAGE_KEY_DataLength);
  if (len_t) {
    int total = (int)len_t->value->int32;
    free_recv();
    if (total < 0 || total > MAX_BLOB_BYTES) {
      return;
    }
    s_recv.total_size = total;
    s_recv.bytes_written = 0;
    s_recv.session_id = sid;
    s_recv.is_map = is_map;
    s_recv.slot = slot;
    if (total == 0) {
      s_recv.buf = NULL;
      s_recv.active = true;
    } else {
      s_recv.buf = alloc_with_evict((size_t)total, slot);
      if (!s_recv.buf) {
        free_recv();
        return;
      }
      s_recv.active = true;
    }
  }

  Tuple *chunk_t = dict_find(iter, MESSAGE_KEY_DataChunk);
  if (chunk_t) {
    if (!s_recv.active || !s_recv.buf || s_recv.is_map != is_map || (!is_map && s_recv.slot != slot)) {
      return;
    }
    Tuple *index_t = dict_find(iter, MESSAGE_KEY_Index);
    Tuple *size_t_val = dict_find(iter, MESSAGE_KEY_ChunkSize);
    if (!index_t || !size_t_val) {
      return;
    }
    int index = (int)index_t->value->int32;
    int nbytes = (int)size_t_val->value->int32;
    if (index < 0 || nbytes < 0 || (uint16_t)nbytes > chunk_t->length ||
        index + nbytes > s_recv.total_size) {
      free_recv();
      return;
    }
    memcpy(s_recv.buf + index, chunk_t->value->data, (size_t)nbytes);
    if (index + nbytes > s_recv.bytes_written) {
      s_recv.bytes_written = index + nbytes;
    }
  }

  Tuple *done_t = dict_find(iter, MESSAGE_KEY_Complete);
  if (done_t) {
    if (!s_recv.active || s_recv.is_map != is_map || (!is_map && s_recv.slot != slot)) {
      return;
    }
    if (s_recv.bytes_written < s_recv.total_size) {
      free_recv();
      return;
    }
    if (is_map) {
      apply_completed_map();
    } else {
      Tuple *ft_t = dict_find(iter, MESSAGE_KEY_FrameTime);
      Tuple *rain_t = dict_find(iter, MESSAGE_KEY_RainPx);
      time_t ft = ft_t ? (time_t)ft_t->value->uint32 : 0;
      uint32_t rain_px = rain_t ? rain_t->value->uint32 : (s_recv.total_size > 0 ? 1 : 0);
      apply_completed_slot(slot, ft, rain_px);
    }
  }
}

static void outbox_sent(DictionaryIterator *iter, void *context) {
  (void)iter;
  (void)context;
  int sent_zoom = s_zoom_inflight;
  s_zoom_inflight = 0;
  bool zoom_newer = s_pending_zoom && s_zoom != sent_zoom;
  s_pending_refresh = false;
  if (!zoom_newer) {
    s_pending_zoom = false;
    s_pending_want = false;
    s_outbox_retries = 0;
    cancel_timer(&s_outbox_timer);
    return;
  }
  // A newer zoom level was chosen while the previous AppMessage was in flight.
  s_pending_want = true;
  s_outbox_retries = 0;
  send_request_now();
}

static void outbox_failed(DictionaryIterator *iter, AppMessageResult reason, void *context) {
  (void)iter;
  (void)reason;
  (void)context;
  if (s_pending_want || s_pending_zoom) {
    schedule_outbox_retry();
  }
}

static void inbox_dropped(AppMessageResult reason, void *context) {
  (void)reason;
  (void)context;
  free_recv();
}

static void bt_handler(bool connected) {
  s_bt_connected = connected;
  if (!connected) {
    stop_playback();
    cancel_timer(&s_outbox_timer);
    cancel_timer(&s_watchdog_timer);
    splash_dismiss_now();
    mark_ui_dirty();
    return;
  }
  s_global_err = ERR_NONE;
  if (s_slots[s_cursor].state != SLOT_READY || !s_map_bitmap) {
    request_current_slot(false);
  } else {
    mark_ui_dirty();
  }
}

// Render RLE rain overlay directly into the framebuffer.
// Zero allocations, <0.5ms per frame switch. The phone encodes the RLE at the
// same canvas size the watch renders (200 on emery, 260 on gabbro), so pixels
// are written 1:1 with no scaling.
static void rain_update(Layer *layer, GContext *ctx) {
  (void)layer;
  SlotData *sd = &s_slots[s_cursor];
  if (sd->state != SLOT_READY || !sd->rle || sd->rle_len <= 0) {
    return;
  }
  GBitmap *fb = graphics_capture_frame_buffer(ctx);
  if (!fb) {
    return;
  }
  const int radar_px = s_radar_px;
  const int radar_pixels = radar_px * radar_px;
  const uint8_t *rle = sd->rle;
  int len = sd->rle_len;
  int i = 0;
  int pos = 0;
  while (i < len && pos < radar_pixels) {
    uint8_t b = rle[i++];
    if (b < 0x40) {
      pos += (int)b + 1;
    } else if (b < 0x80) {
      pos += ((int)(b - 0x40) + 1) * 64;
    } else {
      int lvl = 0;
      int run = 0;
      if (b < 0xE0) {
        lvl = ((b - 0x80) >> 4) + 1;
        run = (b & 0x0F) + 1;
      } else if (b <= 0xE5 && i < len) {
        lvl = (b - 0xE0) + 1;
        run = rle[i++];
      }
      if (lvl < 1 || lvl > 6 || run <= 0) {
        continue;
      }
      uint8_t col = RAIN_ARGB[lvl];
      while (run > 0 && pos < radar_pixels) {
        int y = pos / radar_px;
        int x = pos - y * radar_px;
        int span = radar_px - x;
        if (span > run) {
          span = run;
        }
        GBitmapDataRowInfo info = gbitmap_get_data_row_info(fb, (uint16_t)y);
        int x0 = x < info.min_x ? info.min_x : x;
        int x1 = x + span;
        if (x1 > info.max_x + 1) {
          x1 = info.max_x + 1;
        }
        if (x1 > x0) {
          memset(info.data + x0, col, (size_t)(x1 - x0));
        }
        pos += span;
        run -= span;
      }
    }
  }
  graphics_release_frame_buffer(ctx, fb);
}

static void cross_update(Layer *layer, GContext *ctx) {
  (void)layer;
  int cx = s_radar_px / 2;
  int cy = s_radar_px / 2;
  int outer = (s_radar_px * 6 + 100) / 200;
  int inner = (s_radar_px * 4 + 100) / 200;
  graphics_context_set_stroke_color(ctx, GColorBlack);
  graphics_draw_line(ctx, GPoint(cx - outer, cy), GPoint(cx + outer, cy));
  graphics_draw_line(ctx, GPoint(cx, cy - outer), GPoint(cx, cy + outer));
  graphics_context_set_stroke_color(ctx, GColorRed);
  graphics_draw_line(ctx, GPoint(cx - inner, cy), GPoint(cx + inner, cy));
  graphics_draw_line(ctx, GPoint(cx, cy - inner), GPoint(cx, cy + inner));
}

static void draw_pill(GContext *ctx, const char *text, GColor bg, GColor fg, GColor border) {
  // Emery: 152x22 at (24, 6). Gabbro (round): narrower in the safe top-center area.
  int w = s_is_round ? 160 : 152;
  int y = s_is_round ? 28 : 6;
  GRect box = GRect((s_radar_px - w) / 2, y, w, 22);
  graphics_context_set_fill_color(ctx, bg);
  graphics_fill_rect(ctx, box, 4, GCornersAll);
  graphics_context_set_stroke_color(ctx, border);
  graphics_draw_round_rect(ctx, box, 4);
  graphics_context_set_text_color(ctx, fg);
  graphics_draw_text(
    ctx,
    text,
    fonts_get_system_font(FONT_KEY_GOTHIC_14_BOLD),
    GRect(box.origin.x + 4, y + 1, w - 8, 18),
    GTextOverflowModeTrailingEllipsis,
    GTextAlignmentCenter,
    NULL
  );
}

static void status_update(Layer *layer, GContext *ctx) {
  (void)layer;
  SlotState st = s_slots[s_cursor].state;

  // Once the basemap AND current radar slot are loaded and no error/refresh is active,
  // leave the 200x200 radar canvas 100% unobstructed.
  if (s_map_bitmap && st == SLOT_READY && s_bt_connected && !s_refreshing && s_global_err == ERR_NONE) {
    return;
  }

  // If the basemap is already on screen, show only a compact non-blocking top pill.
  if (s_map_bitmap) {
    if (!s_bt_connected) {
      draw_pill(ctx, "No phone connection", GColorBlack, GColorSunsetOrange, GColorSunsetOrange);
    } else if (s_global_err == ERR_NO_RADAR) {
      draw_pill(ctx, "Radar offline (Sel)", GColorBlack, GColorSunsetOrange, GColorSunsetOrange);
    } else if (s_global_err == ERR_NO_GPS) {
      draw_pill(ctx, "No GPS (Sel retry)", GColorBlack, GColorSunsetOrange, GColorSunsetOrange);
    } else if (s_global_err == ERR_TIMEOUT) {
      draw_pill(ctx, "Timed out (Sel retry)", GColorBlack, GColorSunsetOrange, GColorSunsetOrange);
    } else if (s_refreshing) {
      draw_pill(ctx, "Refreshing radar...", GColorBlack, GColorYellow, GColorYellow);
    } else if (st == SLOT_GAP) {
      draw_pill(ctx, "No radar for this slot", GColorBlack, GColorLightGray, GColorDarkGray);
    } else if (st != SLOT_READY) {
      draw_pill(ctx, "Loading radar...", GColorBlack, GColorYellow, GColorYellow);
    }
    return;
  }

  // No basemap yet: draw centered startup card with explicit live stage.
  GRect card = s_is_round ? GRect(30, 96, 200, 68) : GRect(14, 62, 172, 68);
  GRect title_rect = s_is_round ? GRect(38, 104, 184, 24) : GRect(20, 70, 160, 24);
  GRect sub_rect = s_is_round ? GRect(38, 132, 184, 22) : GRect(20, 98, 160, 22);
  graphics_context_set_fill_color(ctx, GColorWhite);
  graphics_fill_rect(ctx, card, 5, GCornersAll);
  graphics_context_set_stroke_color(ctx, GColorBlack);
  graphics_draw_round_rect(ctx, card, 5);
  graphics_context_set_text_color(ctx, GColorBlack);

  const char *title = "Loading radar";
  const char *sub = "Fetching map & rain";
  if (!s_bt_connected) {
    title = "No phone";
    sub = "Reconnect Bluetooth";
  } else if (!s_js_ready) {
    title = "Connecting";
    sub = "Waiting for phone";
  } else if (s_global_err == ERR_NO_RADAR) {
    title = "Radar offline";
    sub = "Press Select to retry";
  } else if (s_global_err == ERR_NO_GPS) {
    title = "No GPS";
    sub = "Press Select to retry";
  } else if (s_global_err == ERR_TIMEOUT) {
    title = "Timed out";
    sub = "Press Select to retry";
  }

  graphics_draw_text(
    ctx,
    title,
    fonts_get_system_font(FONT_KEY_GOTHIC_18_BOLD),
    title_rect,
    GTextOverflowModeTrailingEllipsis,
    GTextAlignmentCenter,
    NULL
  );
  graphics_draw_text(
    ctx,
    sub,
    fonts_get_system_font(FONT_KEY_GOTHIC_14),
    sub_rect,
    GTextOverflowModeTrailingEllipsis,
    GTextAlignmentCenter,
    NULL
  );
}

static void footer_update(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);
  int fw = bounds.size.w;
  int corner = s_is_round ? 4 : 0;
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx, bounds, corner, s_is_round ? GCornersAll : GCornerNone);

  // Top 6px: 9-slot timeline bar showing cache status + rain presence at a glance.
  // 1px black top border separates the bar from white map land.
  // Emery (fw=200): 9 segments, x = 2 + i * 22, width = 20.
  // Gabbro (fw=164): 9 segments, x = 2 + i * 18, width = 16.
  const int bar_margin = 2;
  const int bar_gap = 2;
  int seg_w = (fw - 2 * bar_margin - (SLOT_COUNT - 1) * bar_gap) / SLOT_COUNT;
  int i;
  for (i = 0; i < SLOT_COUNT; i++) {
    int x = bar_margin + i * (seg_w + bar_gap);
    SlotState sst = s_slots[i].state;
    GColor c = GColorDarkGray;
    if (sst == SLOT_READY) {
      c = s_slots[i].rain_px > 0 ? GColorVividCerulean : GColorMintGreen;
    } else if (sst == SLOT_GAP) {
      c = GColorDarkCandyAppleRed;
    } else if (sst == SLOT_LOADING) {
      c = GColorChromeYellow;
    }
    if (i == s_cursor) {
      graphics_context_set_fill_color(ctx, s_playing ? GColorChromeYellow : GColorWhite);
      graphics_fill_rect(ctx, GRect(x, 1, seg_w, 2), 0, GCornerNone);
      graphics_context_set_fill_color(ctx, c);
      graphics_fill_rect(ctx, GRect(x, 3, seg_w, 3), 0, GCornerNone);
    } else {
      graphics_context_set_fill_color(ctx, c);
      graphics_fill_rect(ctx, GRect(x, 3, seg_w, 2), 0, GCornerNone);
    }
  }

  // Bottom 22px: Time + offset on left, explicit status badge (RAIN / DRY / ... / N/A) on right.
  GFont font = fonts_get_system_font(s_is_round ? FONT_KEY_GOTHIC_14_BOLD : FONT_KEY_GOTHIC_18_BOLD);
  int text_y = s_is_round ? 6 : 5;
  int text_h = s_is_round ? 18 : 22;
  GRect full_text = GRect(4, text_y, fw - 8, text_h);

  if (!s_bt_connected) {
    graphics_context_set_text_color(ctx, GColorSunsetOrange);
    graphics_draw_text(
      ctx,
      "No phone",
      font,
      full_text,
      GTextOverflowModeTrailingEllipsis,
      GTextAlignmentCenter,
      NULL
    );
    return;
  }

  if (!s_js_ready && s_slots[s_cursor].state != SLOT_READY) {
    graphics_context_set_text_color(ctx, GColorYellow);
    graphics_draw_text(
      ctx,
      "Connecting...",
      font,
      full_text,
      GTextOverflowModeTrailingEllipsis,
      GTextAlignmentCenter,
      NULL
    );
    return;
  }

  if (s_global_err != ERR_NONE && s_slots[s_cursor].state != SLOT_READY) {
    const char *msg =
      s_global_err == ERR_NO_GPS ? "No GPS · Sel" :
      s_global_err == ERR_NO_RADAR ? "No radar · Sel" : "Retry · Sel";
    graphics_context_set_text_color(ctx, GColorSunsetOrange);
    graphics_draw_text(
      ctx,
      msg,
      font,
      full_text,
      GTextOverflowModeTrailingEllipsis,
      GTextAlignmentCenter,
      NULL
    );
    return;
  }

  SlotData *sd = &s_slots[s_cursor];
  time_t when = sd->state == SLOT_READY && sd->frame_time > 0
                  ? sd->frame_time
                  : (s_origin > 0 ? s_origin + SLOT_OFFSETS[s_cursor] * 60 : 0);
  int off = SLOT_OFFSETS[s_cursor];
  char left_buf[24];
  if (when > 0) {
    struct tm *tm = localtime(&when);
    if (off > 0) {
      snprintf(left_buf, sizeof(left_buf), "%02d:%02d +%dm", tm->tm_hour, tm->tm_min, off);
    } else if (off < 0) {
      snprintf(left_buf, sizeof(left_buf), "%02d:%02d %dm", tm->tm_hour, tm->tm_min, off);
    } else {
      snprintf(left_buf, sizeof(left_buf), "%02d:%02d now", tm->tm_hour, tm->tm_min);
    }
  } else if (off > 0) {
    snprintf(left_buf, sizeof(left_buf), "+%dm", off);
  } else if (off < 0) {
    snprintf(left_buf, sizeof(left_buf), "%dm", off);
  } else {
    snprintf(left_buf, sizeof(left_buf), "Now");
  }

  if (s_zoom_mode) {
    snprintf(left_buf, sizeof(left_buf), "Zoom %d", s_zoom);
  }

  const char *badge = "...";
  GColor badge_col = GColorYellow;
  if (s_zoom_mode) {
    badge = "ZOOM";
    badge_col = GColorCyan;
  } else if (s_refreshing) {
    badge = "SYNC";
    badge_col = GColorYellow;
  } else if (sd->state == SLOT_READY) {
    if (sd->rain_px > 0) {
      badge = "RAIN";
      badge_col = GColorCyan;
    } else {
      badge = "DRY";
      badge_col = GColorScreaminGreen;
    }
  } else if (sd->state == SLOT_GAP) {
    badge = "N/A";
    badge_col = GColorSunsetOrange;
  }

  int badge_x = fw - 60;
  int left_x = 6;
  if (s_playing && s_play_icon_path) {
    graphics_context_set_fill_color(ctx, GColorChromeYellow);
    gpath_draw_filled(ctx, s_play_icon_path);
    left_x = 18;
  }

  graphics_context_set_text_color(ctx, GColorWhite);
  graphics_draw_text(
    ctx,
    left_buf,
    font,
    GRect(left_x, text_y, badge_x - left_x, text_h),
    GTextOverflowModeTrailingEllipsis,
    GTextAlignmentLeft,
    NULL
  );

  graphics_context_set_text_color(ctx, badge_col);
  graphics_draw_text(
    ctx,
    badge,
    font,
    GRect(badge_x, text_y, 54, text_h),
    GTextOverflowModeTrailingEllipsis,
    GTextAlignmentRight,
    NULL
  );
}

static void window_load(Window *window) {
  Layer *root = window_get_root_layer(window);
  GRect root_bounds = layer_get_bounds(root);
  window_set_background_color(window, GColorWhite);

  // Emery: 200x228 with a 200x200 radar and a 200x28 footer below it.
  // Gabbro: 260x260 round; radar fills the whole canvas and the footer is a
  // narrower centered overlay near the bottom so its text stays inside the circle.
  s_is_round = (root_bounds.size.w == root_bounds.size.h);
  s_radar_px = root_bounds.size.w;
  GRect footer_frame = s_is_round
                         ? GRect((s_radar_px - 164) / 2, 200, 164, FOOTER_PX)
                         : GRect(0, s_radar_px, s_radar_px, FOOTER_PX);

  s_map_layer = bitmap_layer_create(GRect(0, 0, s_radar_px, s_radar_px));
  bitmap_layer_set_background_color(s_map_layer, GColorLightGray);
  layer_add_child(root, bitmap_layer_get_layer(s_map_layer));

  s_rain_layer = layer_create(GRect(0, 0, s_radar_px, s_radar_px));
  layer_set_update_proc(s_rain_layer, rain_update);
  layer_add_child(root, s_rain_layer);

  s_cross_layer = layer_create(GRect(0, 0, s_radar_px, s_radar_px));
  layer_set_update_proc(s_cross_layer, cross_update);
  layer_add_child(root, s_cross_layer);

  s_status_layer = layer_create(GRect(0, 0, s_radar_px, s_radar_px));
  layer_set_update_proc(s_status_layer, status_update);
  layer_add_child(root, s_status_layer);

  s_footer_layer = layer_create(footer_frame);
  layer_set_update_proc(s_footer_layer, footer_update);
  layer_add_child(root, s_footer_layer);

  static const GPathInfo play_icon_info = {.num_points = 3, .points = s_play_pts};
  s_play_icon_path = gpath_create(&play_icon_info);

  s_bt_connected = connection_service_peek_pebble_app_connection();
  connection_service_subscribe((ConnectionHandlers){
    .pebble_app_connection_handler = bt_handler
  });

  if (s_bt_connected) {
    s_slots[s_cursor].state = SLOT_LOADING;
    splash_init(root);
    start_watchdog(900);
  }
}

static void window_unload(Window *window) {
  (void)window;
  connection_service_unsubscribe();
  stop_playback();
  cancel_timer(&s_outbox_timer);
  cancel_timer(&s_watchdog_timer);
  set_fast_comm(false);
  splash_deinit();
  if (s_play_icon_path) {
    gpath_destroy(s_play_icon_path);
    s_play_icon_path = NULL;
  }
  drop_map();
  free_recv();
  clear_all_slots();
  bitmap_layer_destroy(s_map_layer);
  layer_destroy(s_rain_layer);
  layer_destroy(s_cross_layer);
  layer_destroy(s_status_layer);
  layer_destroy(s_footer_layer);
}

static void init(void) {
  if (persist_exists(ZOOM_PERSIST_KEY)) {
    s_zoom = clamp_zoom((int)persist_read_int(ZOOM_PERSIST_KEY));
  }
  // Shift BLE radio into reduced sniff interval (~20ms vs ~400ms) immediately on launch
  // so the initial phone handshake, basemap, and radar transfer at full speed.
  set_fast_comm(true);
  s_window = window_create();
  window_set_click_config_provider(s_window, click_config);
  window_set_window_handlers(s_window, (WindowHandlers){
    .load = window_load,
    .unload = window_unload,
  });
  uint32_t max_inbox = app_message_inbox_size_maximum();
  uint32_t inbox = max_inbox < INBOX_TARGET ? max_inbox : INBOX_TARGET;
  app_message_register_inbox_received(inbox_received);
  app_message_register_inbox_dropped(inbox_dropped);
  app_message_register_outbox_sent(outbox_sent);
  app_message_register_outbox_failed(outbox_failed);
  app_message_open(inbox, OUTBOX_SIZE);
  window_stack_push(s_window, true);
}

static void deinit(void) {
  set_fast_comm(false);
  window_destroy(s_window);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}
