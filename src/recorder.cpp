#include "recorder.h"

#include "audio_apps.h"
#include "protocol.h"
#include "screen_capture.h"
#include "wall_clock.h"
#include "wgc_border.h"

#include <util/windows/window-helpers.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>

namespace {

constexpr char kLeagueWindow[] = "League of Legends (TM) Client:RiotWindowClass:League of Legends.exe";
constexpr uint32_t kDefaultWidth = 1920;
constexpr uint32_t kDefaultHeight = 1080;
constexpr uint32_t kDefaultFps = 60;
constexpr long long kKeyframesPerAnchorCheck = 30;
constexpr auto kStopTimeout = std::chrono::seconds(30);

// Outputs signal their stop from their own threads; stop() waits for all of them here.
std::mutex stop_mutex;
std::condition_variable stop_cv;

bool encoder_registered(const char *id) {
  const char *type = nullptr;
  for (size_t i = 0; obs_enum_encoder_types(i, &type); i++) {
    if (strcmp(type, id) == 0) {
      return true;
    }
  }
  return false;
}

// win-capture's method values: monitor_capture is 1 = DXGI, 2 = WGC; window_capture is 1 = BitBlt, 2 = WGC.
constexpr long long kMethodAuto = 0;
constexpr long long kMethodWgc = 2;
constexpr long long kMethodDxgi = 1;
constexpr double kWindowLookupIntervalS = 1.0;

double now_ms() {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Window handles cross the protocol as signed 64-bit integers, like the app holds them.
HWND to_hwnd(long long value) {
  return reinterpret_cast<HWND>(static_cast<intptr_t>(value));
}

HWND find_game_window() {
  return FindWindowW(L"RiotWindowClass", nullptr);
}

// Monitor handles only carry 32 bits, sign-extended: one with the high bit set can reach us zero-extended.
HMONITOR to_hmonitor(long long value) {
  return reinterpret_cast<HMONITOR>(static_cast<intptr_t>(static_cast<int32_t>(static_cast<uint32_t>(value))));
}

bool monitor_exists(HMONITOR monitor) {
  MONITORINFO info{};
  info.cbSize = sizeof(info);
  return monitor && GetMonitorInfoW(monitor, &info);
}

// The screen holding the game, else the one the app named if still plugged in, else the primary one.
HMONITOR pick_monitor(HWND game, long long monitor_handle) {
  HMONITOR monitor = nullptr;
  if (game && IsWindow(game) && !IsIconic(game)) {
    monitor = MonitorFromWindow(game, MONITOR_DEFAULTTONULL);
  }
  if (!monitor && monitor_handle && monitor_exists(to_hmonitor(monitor_handle))) {
    monitor = to_hmonitor(monitor_handle);
  }
  if (!monitor) {
    monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
  }
  return monitor;
}

// monitor_capture matches its monitor_id against the GDI device name (\\.\DISPLAYn) when the interface name does
// not match, and that lookup needs no EnumDisplayDevices call, which fails on some drivers.
std::string gdi_name(HMONITOR monitor) {
  MONITORINFOEXA info{};
  info.cbSize = sizeof(info);
  return GetMonitorInfoA(monitor, &info) ? info.szDevice : "";
}

const char *method_name(const char *source, long long method) {
  if (method == kMethodWgc) {
    return "wgc";
  }
  return strcmp(source, "monitor") == 0 ? "dxgi" : "bitblt";
}

void append_devices(obs_data_t *target, const char *key, const char *source_id) {
  OBSDataArrayAutoRelease devices = obs_data_array_create();
  obs_properties_t *props = obs_get_source_properties(source_id);
  if (obs_property_t *p = obs_properties_get(props, "device_id")) {
    for (size_t i = 0; i < obs_property_list_item_count(p); i++) {
      OBSDataAutoRelease device = obs_data_create();
      obs_data_set_string(device, "id", obs_property_list_item_string(p, i));
      obs_data_set_string(device, "name", obs_property_list_item_name(p, i));
      obs_data_array_push_back(devices, device);
    }
  }
  obs_properties_destroy(props);
  obs_data_set_array(target, key, devices);
}

std::string base_name(const std::string &path) {
  const size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

void set_db(obs_data_t *event, const char *key, double db) {
  if (std::isfinite(db)) {
    obs_data_set_double(event, key, db);
  }
}

}  // namespace

bool Recorder::init() {
  if (!obs_startup("en-US", nullptr, nullptr)) {
    blog(LOG_ERROR, "obs_startup failed");
    return false;
  }
  screen_capture::register_source();

  obs_audio_info audio{};
  audio.samples_per_sec = 48000;
  audio.speakers = SPEAKERS_STEREO;
  if (!obs_reset_audio(&audio)) {
    blog(LOG_ERROR, "obs_reset_audio failed");
    return false;
  }

  if (!reset_video(kDefaultWidth, kDefaultHeight, kDefaultFps)) {
    return false;
  }

  // Allowlist: UI plugins (frontend-tools, decklink-output-ui) abort without a Qt frontend.
  for (const char *module :
       {"win-capture", "win-wasapi", "obs-ffmpeg", "obs-outputs", "obs-nvenc", "obs-qsv11", "obs-x264"}) {
    obs_add_safe_module(module);
  }
  obs_load_all_modules();
  obs_log_loaded_modules();
  obs_post_load_modules();
  return true;
}

void Recorder::shutdown() {
  for (OutputSlot *slot : {&segments_, &vod_}) {
    if (slot->output && obs_output_active(slot->output)) {
      obs_output_force_stop(slot->output);
    }
  }
  release_session();
  audio_.release();
  // Sources are destroyed on a background queue; shutting down before it drains reports them as leaked.
  obs_wait_for_destroy_queue();
  obs_shutdown();
}

void Recorder::handle(obs_data_t *command) {
  const char *cmd = obs_data_get_string(command, "cmd");
  const long long id = obs_data_get_int(command, "id");

  if (strcmp(cmd, "info") == 0) {
    info(id);
  } else if (strcmp(cmd, "start") == 0) {
    start(id, command);
  } else if (strcmp(cmd, "stop") == 0) {
    stop(id);
  } else if (strcmp(cmd, "monitor") == 0) {
    monitor(id, command);
  } else if (strcmp(cmd, "set_volume") == 0) {
    set_volume(id, command);
  } else if (strcmp(cmd, "loudness") == 0) {
    loudness(id, command);
  } else if (strcmp(cmd, "audio_apps") == 0) {
    audio_apps(id);
  } else if (strcmp(cmd, "set_source") == 0) {
    set_source(id, command);
  } else {
    protocol::send_error(cmd, id, "unknown command");
  }
}

void Recorder::info(long long id) {
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "info");
  obs_data_set_int(event, "id", id);
  obs_data_set_string(event, "obsVersion", obs_get_version_string());
  append_devices(event, "inputs", "wasapi_input_capture");
  append_devices(event, "outputs", "wasapi_output_capture");

  OBSDataArrayAutoRelease encoders = obs_data_array_create();
  const char *type = nullptr;
  for (size_t i = 0; obs_enum_encoder_types(i, &type); i++) {
    if (obs_get_encoder_type(type) != OBS_ENCODER_VIDEO) {
      continue;
    }
    OBSDataAutoRelease encoder = obs_data_create();
    obs_data_set_string(encoder, "id", type);
    obs_data_set_string(encoder, "name", obs_encoder_get_display_name(type));
    obs_data_array_push_back(encoders, encoder);
  }
  obs_data_set_array(event, "encoders", encoders);
  obs_data_set_string(event, "defaultEncoder", pick_video_encoder(nullptr));
  obs_data_set_bool(event, "wgcBorderless", wgc_border::removable());

  protocol::send(event);
}

bool Recorder::reset_video(uint32_t width, uint32_t height, uint32_t fps) {
  if (width == width_ && height == height_ && fps == fps_) {
    return true;
  }

  obs_video_info video{};
  video.graphics_module = "libobs-d3d11.dll";
  video.fps_num = fps;
  video.fps_den = 1;
  video.base_width = video.output_width = width;
  video.base_height = video.output_height = height;
  video.output_format = VIDEO_FORMAT_NV12;
  video.colorspace = VIDEO_CS_709;
  video.range = VIDEO_RANGE_PARTIAL;
  // Tests only: renders on another GPU, e.g. to reproduce a screen driven by a GPU OBS does not render on.
  const char *adapter = getenv("RECORDER_HOST_ADAPTER");
  video.adapter = adapter ? static_cast<uint32_t>(atoi(adapter)) : 0;
  video.gpu_conversion = true;
  video.scale_type = OBS_SCALE_BICUBIC;

  const int result = obs_reset_video(&video);
  if (result != OBS_VIDEO_SUCCESS) {
    blog(LOG_ERROR, "obs_reset_video failed: %d", result);
    return false;
  }
  // libobs leaves these at 0 (only the OBS frontend sets them): an HDR desktop then captures black.
  obs_set_video_levels(300.f, 1000.f);
  width_ = width;
  height_ = height;
  fps_ = fps;
  return true;
}

const char *Recorder::pick_video_encoder(const char *requested) {
  if (requested && *requested && encoder_registered(requested)) {
    return requested;
  }
  // Hardware first; a registered hardware encoder already passed OBS's own probe (obs-nvenc-test etc.).
  for (const char *id : {"obs_nvenc_h264_tex", "h264_texture_amf", "obs_qsv11_v2", "obs_x264"}) {
    if (encoder_registered(id)) {
      return id;
    }
  }
  return "obs_x264";
}

obs_source_t *Recorder::create_video_source(obs_data_t *video, std::string &error) {
  const char *kind = obs_data_get_string(video, "source");
  const char *window = obs_data_get_string(video, "window");
  const bool monitor = strcmp(kind, "monitor") == 0;

  if (monitor || strcmp(kind, "window") == 0) {
    const long long method = obs_data_has_user_value(video, "method") ? obs_data_get_int(video, "method")
                             : monitor                                ? kMethodDxgi
                                                                      : kMethodWgc;
    // Never auto: it can pick WGC on a hybrid laptop, and WGC draws a yellow border on Windows 10.
    if (method == kMethodAuto || (method != kMethodDxgi && method != kMethodWgc)) {
      error = "video.method must be 1 or 2";
      return nullptr;
    }
    OBSDataAutoRelease settings = obs_data_create();
    obs_data_set_int(settings, "method", method);
    // The recording is SDR: on an HDR desktop, OBS scales by the screen's own SDR white instead of a fixed guess.
    obs_data_set_bool(settings, "force_sdr", true);
    if (monitor) {
      const HMONITOR handle = pick_monitor(to_hwnd(obs_data_get_int(video, "hwnd")), obs_data_get_int(video, "monitor"));
      const std::string device = gdi_name(handle);
      if (device.empty()) {
        error = "no monitor found";
        return nullptr;
      }
      screen_monitor_ = handle;
      copy_refusal_ = method == kMethodDxgi ? screen_capture::render_device_refusal(handle) : S_OK;
      if (FAILED(copy_refusal_)) {
        obs_data_set_int(settings, "monitor", static_cast<long long>(reinterpret_cast<intptr_t>(handle)));
        obs_data_set_bool(settings, "cursor", true);
        obs_data_set_int(settings, "fps", fps_);
        return obs_source_create(screen_capture::kSourceId, "monitor", settings, nullptr);
      }
      obs_data_set_string(settings, "monitor_id", device.c_str());
      obs_data_set_bool(settings, "capture_cursor", true);
      return obs_source_create("monitor_capture", "monitor", settings, nullptr);
    }
    obs_data_set_string(settings, "window", *window ? window : kLeagueWindow);
    obs_data_set_int(settings, "priority", WINDOW_PRIORITY_EXE);
    obs_data_set_bool(settings, "cursor", true);
    obs_data_set_bool(settings, "client_area", true);
    return obs_source_create("window_capture", "window", settings, nullptr);
  }

  if (*kind && strcmp(kind, "game") != 0) {
    error = std::string("unknown video.source: ") + kind;
    return nullptr;
  }
  OBSDataAutoRelease settings = obs_data_create();
  obs_data_set_string(settings, "capture_mode", "window");
  obs_data_set_string(settings, "window", *window ? window : kLeagueWindow);
  obs_data_set_int(settings, "priority", WINDOW_PRIORITY_EXE);
  obs_data_set_bool(settings, "anti_cheat_hook", true);
  obs_data_set_bool(settings, "capture_cursor", false);
  obs_data_set_bool(settings, "capture_overlays", false);
  return obs_source_create("game_capture", "game", settings, nullptr);
}

// Puts a new video source on screen, at start or while recording: the outputs keep running, so the replay has
// no cut. The source goes into a scene of its own, hidden before that scene is shown when it captures the screen,
// so no desktop frame can be drawn before the focus rule decides.
bool Recorder::use_video_source(obs_data_t *video, const char *reason, std::string &error) {
  OBSSourceAutoRelease source = create_video_source(video, error);
  if (!source) {
    return false;
  }

  stop_masking();
  hooked_.Disconnect();
  unhooked_.Disconnect();
  ever_hooked_ = false;
  hook_timeout_ms_ = 0;
  fallback_video_ = nullptr;
  screen_video_ = nullptr;

  OBSSceneAutoRelease scene = obs_scene_create_private("dpm");
  obs_sceneitem_t *item = obs_scene_add(scene, source);
  vec2 bounds;
  vec2_set(&bounds, (float)width_, (float)height_);
  obs_sceneitem_set_bounds_type(item, OBS_BOUNDS_SCALE_INNER);
  obs_sceneitem_set_bounds(item, &bounds);

  const char *id = obs_source_get_id(source);
  const bool copied = strcmp(id, screen_capture::kSourceId) == 0;
  const bool screen = copied || strcmp(id, "monitor_capture") == 0;
  if (screen) {
    const long long hwnd = obs_data_get_int(video, "hwnd");
    game_window_ = hwnd ? to_hwnd(hwnd) : find_game_window();
    window_lookup_s_ = 0;
    gate_ = {};
    stall_ = {};
    retry_hidden_ = false;
    follow_ = {};
    follow_failed_ = false;
    obs_data_addref(video);
    screen_video_ = video;
    obs_sceneitem_set_visible(item, false);
  } else if (strcmp(id, "game_capture") == 0) {
    signal_handler_t *sh = obs_source_get_signal_handler(source);
    hooked_.Connect(sh, "hooked", on_hooked, this);
    unhooked_.Connect(sh, "unhooked", on_unhooked, this);
    hook_started_ms_ = now_ms();
    hook_timeout_ms_ = obs_data_get_double(video, "hookTimeoutSec") * 1000.0;
    fallback_video_ = obs_data_get_obj(video, "fallback");
  }

  obs_set_output_source(0, obs_scene_get_source(scene));
  scene_ = std::move(scene);
  video_source_ = std::move(source);
  video_item_ = item;
  if (screen) {
    masking_ = true;
    obs_add_tick_callback(on_mask_tick, this);
  }

  const char *kind = screen ? "monitor" : strcmp(id, "window_capture") == 0 ? "window" : "game";
  OBSDataAutoRelease settings = obs_source_get_settings(video_source_);
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "source");
  obs_data_set_string(event, "source", kind);
  const char *method = strcmp(kind, "game") == 0 ? "hook" : method_name(kind, obs_data_get_int(settings, "method"));
  obs_data_set_string(event, "method", method);
  if (strcmp(method, "wgc") == 0) {
    obs_data_set_bool(event, "border", !wgc_border::removable());
  }
  obs_data_set_string(event, "reason", reason);
  if (copied) {
    // OBS cannot duplicate this screen from its render GPU: frames come from the GPU that drives it, via the CPU.
    char refusal[16];
    snprintf(refusal, sizeof(refusal), "%08lX", static_cast<unsigned long>(copy_refusal_));
    obs_data_set_bool(event, "copy", true);
    obs_data_set_string(event, "refusal", refusal);
  }
  if (screen) {
    obs_data_set_string(event, "monitor", gdi_name(screen_monitor_).c_str());
  }
  protocol::send(event);
  if (screen) {
    OBSDataAutoRelease masked = obs_data_create();
    obs_data_set_string(masked, "event", "masked");
    obs_data_set_bool(masked, "masked", true);
    protocol::send(masked);
  }
  return true;
}

void Recorder::stop_masking() {
  if (masking_) {
    // Returns once no tick is running it: the command thread owns the masking state again.
    obs_remove_tick_callback(on_mask_tick, this);
    masking_ = false;
  }
  game_window_ = nullptr;
}

// Runs on the graphics thread before sources tick and render, so hiding here hides this very frame.
void Recorder::on_mask_tick(void *param, float seconds) {
  auto *self = static_cast<Recorder *>(param);
  if (!self->game_window_ || !IsWindow(self->game_window_)) {
    self->window_lookup_s_ += seconds;
    if (self->window_lookup_s_ >= kWindowLookupIntervalS) {
      self->window_lookup_s_ = 0;
      self->game_window_ = find_game_window();
    }
  }
  const HWND game = self->game_window_;
  // No game window known counts as "not in front": when in doubt, show nothing.
  const bool in_front = game && GetForegroundWindow() == game && !IsIconic(game);
  const double now = now_ms();
  const bool was_shown = self->gate_.shown();
  const bool shown = self->gate_.update(in_front, now);
  if (shown != was_shown) {
    OBSDataAutoRelease event = obs_data_create();
    obs_data_set_string(event, "event", "masked");
    obs_data_set_bool(event, "masked", !shown);
    protocol::send(event);
  }

  // A retry hides the source for one tick: OBS then drops the duplication and recreates it when shown again.
  bool visible = shown;
  if (self->retry_hidden_) {
    self->retry_hidden_ = false;
  } else {
    const bool has_image = obs_source_get_width(self->video_source_) > 0;
    switch (self->stall_.update(shown, has_image, now)) {
      case capture_rules::StallWatch::Action::stalled:
      case capture_rules::StallWatch::Action::recovered: {
        OBSDataAutoRelease event = obs_data_create();
        obs_data_set_string(event, "event", "stalled");
        obs_data_set_bool(event, "stalled", self->stall_.stalled());
        protocol::send(event);
        break;
      }
      case capture_rules::StallWatch::Action::retry:
        visible = false;
        self->retry_hidden_ = true;
        break;
      case capture_rules::StallWatch::Action::none:
        break;
    }
  }
  if (visible != obs_sceneitem_visible(self->video_item_)) {
    obs_sceneitem_set_visible(self->video_item_, visible);
  }
}

void Recorder::set_source(long long id, obs_data_t *params) {
  if (!scene_) {
    protocol::send_error("set_source", id, "not recording");
    return;
  }
  OBSDataAutoRelease video = obs_data_get_obj(params, "video");
  std::string error;
  if (!video || !use_video_source(video, "requested", error)) {
    protocol::send_error("set_source", id, error.empty() ? "missing video" : error);
    return;
  }
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "ok");
  obs_data_set_int(event, "id", id);
  protocol::send(event);
}

void Recorder::poll() {
  if (!video_source_) {
    return;
  }
  follow_screen();
  if (!capture_rules::hook_expired(ever_hooked_, hook_started_ms_, now_ms(), hook_timeout_ms_)) {
    return;
  }
  hook_timeout_ms_ = 0;
  obs_data_t *fallback = fallback_video_;
  obs_data_addref(fallback);
  OBSDataAutoRelease owned(fallback);

  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "hook_timeout");
  obs_data_set_bool(event, "fallback", fallback != nullptr);
  protocol::send(event);

  std::string error;
  if (fallback && !use_video_source(fallback, "hook_timeout", error)) {
    OBSDataAutoRelease warning = obs_data_create();
    obs_data_set_string(warning, "event", "warning");
    obs_data_set_string(warning, "message", ("fallback source failed: " + error).c_str());
    protocol::send(warning);
  }
}

// The game moved to another screen, or its screen was unplugged and plugged back in under a new handle:
// the capture is rebuilt on the screen the game is on now.
void Recorder::follow_screen() {
  if (!screen_video_) {
    return;
  }
  const long long hwnd = obs_data_get_int(screen_video_, "hwnd");
  const HMONITOR target = pick_monitor(hwnd ? to_hwnd(hwnd) : find_game_window(),
                                       obs_data_get_int(screen_video_, "monitor"));
  const bool elsewhere = target != screen_monitor_ || !monitor_exists(screen_monitor_);
  if (!follow_.update(elsewhere, now_ms())) {
    return;
  }
  obs_data_t *video = screen_video_;
  obs_data_addref(video);
  OBSDataAutoRelease owned(video);
  std::string error;
  if (!use_video_source(video, "monitor_changed", error) && !follow_failed_) {
    follow_failed_ = true;
    OBSDataAutoRelease warning = obs_data_create();
    obs_data_set_string(warning, "event", "warning");
    obs_data_set_string(warning, "message", ("cannot follow the game's screen: " + error).c_str());
    protocol::send(warning);
  }
}

bool Recorder::recording() const {
  return segments_.running || vod_.running;
}

bool Recorder::start_output(OutputSlot &slot, const char *type, obs_data_t *settings, std::string &error) {
  slot.output = obs_output_create(type, slot.name, settings, nullptr);
  if (!slot.output) {
    error = std::string("cannot create ") + type;
    return false;
  }
  obs_output_set_video_encoder(slot.output, video_encoder_);
  const auto &encoders = audio_.encoders();
  for (size_t track = 0; track < encoders.size(); track++) {
    obs_output_set_audio_encoder(slot.output, encoders[track], track);
  }
  slot.start_signal.Connect(obs_output_get_signal_handler(slot.output), "start", on_output_start, &slot);
  slot.stop_signal.Connect(obs_output_get_signal_handler(slot.output), "stop", on_output_stop, &slot);
  {
    std::lock_guard lock(stop_mutex);
    slot.running = true;
  }
  if (!obs_output_start(slot.output)) {
    const char *last = obs_output_get_last_error(slot.output);
    error = std::string(slot.name) + " output start failed: " + (last ? last : "unknown");
    std::lock_guard lock(stop_mutex);
    slot.running = false;
    return false;
  }
  return true;
}

void Recorder::start(long long id, obs_data_t *params) {
  if (recording()) {
    protocol::send_error("start", id, "already recording");
    return;
  }
  release_session();

  // The ring: fixed-length MPEG-TS segments named {prefix}_{000000}.ts, which clips are cut from.
  OBSDataAutoRelease out = obs_data_get_obj(params, "output");
  OBSDataAutoRelease segments = out ? obs_data_get_obj(out, "segments") : nullptr;
  if (!segments) {
    protocol::send_error("start", id, "missing output.segments");
    return;
  }
  const std::string directory = obs_data_get_string(segments, "directory");
  const std::string prefix = obs_data_get_string(segments, "prefix");
  const uint32_t segment_seconds = (uint32_t)obs_data_get_int(segments, "seconds");
  if (directory.empty() || prefix.empty() || segment_seconds == 0) {
    protocol::send_error("start", id, "segments needs directory, prefix and seconds");
    return;
  }
  const std::string first_segment = directory + "/" + prefix + "_000000.ts";
  OBSDataAutoRelease segment_settings = obs_data_create();
  obs_data_set_string(segment_settings, "path", first_segment.c_str());
  obs_data_set_bool(segment_settings, "split_file", true);
  obs_data_set_int(segment_settings, "max_time_sec", segment_seconds);
  obs_data_set_int(segment_settings, "max_size_mb", 0);
  obs_data_set_bool(segment_settings, "allow_overwrite", true);
  obs_data_set_string(segment_settings, "directory", directory.c_str());
  obs_data_set_string(segment_settings, "format", (prefix + "_{seq}").c_str());
  obs_data_set_string(segment_settings, "extension", "ts");
  // The replay, written as the game plays: Hybrid MP4 stays readable if anything crashes, and needs
  // no remux at the end.
  vod_path_ = obs_data_get_string(out, "vod");

  OBSDataAutoRelease video = obs_data_get_obj(params, "video");
  if (!video) {
    video = obs_data_create();
  }
  obs_data_set_default_int(video, "width", kDefaultWidth);
  obs_data_set_default_int(video, "height", kDefaultHeight);
  obs_data_set_default_int(video, "fps", kDefaultFps);
  obs_data_set_default_int(video, "bitrateKbps", 20000);

  if (!reset_video((uint32_t)obs_data_get_int(video, "width"), (uint32_t)obs_data_get_int(video, "height"),
                   (uint32_t)obs_data_get_int(video, "fps"))) {
    protocol::send_error("start", id, "video reset failed");
    return;
  }

  std::string error;
  if (!use_video_source(video, "start", error)) {
    protocol::send_error("start", id, error.empty() ? "video source creation failed" : error);
    release_session();
    return;
  }

  // Recording replaces any mixer monitoring: the same sources would be opened twice.
  OBSDataArrayAutoRelease tracks = obs_data_get_array(params, "audio");
  if (!audio_.create(tracks, error) || !audio_.create_encoders(error)) {
    protocol::send_error("start", id, error);
    release_session();
    return;
  }

  const char *encoder_id = pick_video_encoder(obs_data_get_string(video, "encoder"));
  OBSDataAutoRelease encoder_settings = obs_data_create();
  obs_data_set_string(encoder_settings, "rate_control", "CBR");
  obs_data_set_int(encoder_settings, "bitrate", obs_data_get_int(video, "bitrateKbps"));
  // Segments split on keyframes, so the GOP is the segment length.
  obs_data_set_int(encoder_settings, "keyint_sec", segment_seconds);
  video_encoder_ = obs_video_encoder_create(encoder_id, "video", encoder_settings, nullptr);
  if (!video_encoder_) {
    protocol::send_error("start", id, std::string("video encoder creation failed: ") + encoder_id);
    release_session();
    return;
  }
  obs_encoder_set_video(video_encoder_, obs_get_video());

  {
    std::lock_guard lock(clock_mutex_);
    keyframes_ = 0;
    anchored_ = false;
    last_keyframe_wall_ms_ = 0;
    last_video_wall_ms_ = 0;
    segment_file_ = base_name(first_segment);
    segment_start_wall_ms_ = 0;
  }
  audio_.start_loudness();

  if (!start_output(segments_, "ffmpeg_muxer", segment_settings, error)) {
    protocol::send_error("start", id, error);
    release_session();
    return;
  }
  file_changed_.Connect(obs_output_get_signal_handler(segments_.output), "file_changed", on_file_changed, this);
  obs_output_add_packet_callback(segments_.output, on_packet, this);

  if (!vod_path_.empty()) {
    OBSDataAutoRelease vod_settings = obs_data_create();
    obs_data_set_string(vod_settings, "path", vod_path_.c_str());
    if (!start_output(vod_, "mp4_output", vod_settings, error)) {
      // The ring still records: clips work, and DPM can assemble the replay from it.
      blog(LOG_WARNING, "%s", error.c_str());
      OBSDataAutoRelease warning = obs_data_create();
      obs_data_set_string(warning, "event", "warning");
      obs_data_set_string(warning, "message", error.c_str());
      protocol::send(warning);
      vod_.output = nullptr;
      vod_path_.clear();
    }
  }

  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "starting");
  obs_data_set_int(event, "id", id);
  obs_data_set_string(event, "encoder", encoder_id);
  obs_data_set_string(event, "path", first_segment.c_str());
  obs_data_set_string(event, "vod", vod_path_.c_str());
  obs_data_set_int(event, "width", width_);
  obs_data_set_int(event, "height", height_);
  obs_data_set_int(event, "fps", fps_);
  OBSDataArrayAutoRelease ids = obs_data_array_create();
  for (const std::string &track : audio_.track_ids()) {
    OBSDataAutoRelease entry = obs_data_create();
    obs_data_set_string(entry, "id", track.c_str());
    obs_data_array_push_back(ids, entry);
  }
  obs_data_set_array(event, "tracks", ids);
  protocol::send(event);
}

void Recorder::stop(long long id) {
  if (!recording()) {
    release_session();
    protocol::send_error("stop", id, "not recording");
    return;
  }

  for (OutputSlot *slot : {&segments_, &vod_}) {
    if (slot->output && slot->running) {
      obs_output_stop(slot->output);
    }
  }
  // Muxers flush asynchronously; sources are only released once every file is closed.
  std::unique_lock lock(stop_mutex);
  if (!stop_cv.wait_for(lock, kStopTimeout, [this] { return !recording(); })) {
    lock.unlock();
    blog(LOG_WARNING, "outputs did not stop within 30 s, forcing");
    for (OutputSlot *slot : {&segments_, &vod_}) {
      if (slot->output && obs_output_active(slot->output)) {
        obs_output_force_stop(slot->output);
      }
    }
  } else {
    lock.unlock();
  }

  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "stopped");
  obs_data_set_int(event, "id", id);
  obs_data_set_string(event, "vod", vod_path_.c_str());
  // The whole recording's mix, measured as it played: the replay's normalisation gain needs no second pass.
  set_db(event, "loudnessLufs", audio_.loudness_lufs(0));
  set_db(event, "peakDb", audio_.peak_dbfs(0));
  release_session();
  protocol::send(event);
}

// The mixer's live view outside a game: the same sources as a recording, with meters, and nothing written.
void Recorder::monitor(long long id, obs_data_t *params) {
  if (recording()) {
    protocol::send_error("monitor", id, "recording");
    return;
  }
  OBSDataArrayAutoRelease tracks = obs_data_get_array(params, "audio");
  std::string error;
  if (!audio_.create(tracks, error)) {
    protocol::send_error("monitor", id, error);
    return;
  }
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "monitoring");
  obs_data_set_int(event, "id", id);
  protocol::send(event);
}

void Recorder::set_volume(long long id, obs_data_t *params) {
  if (!audio_.set_volume(obs_data_get_string(params, "track"), obs_data_get_double(params, "volume"))) {
    protocol::send_error("set_volume", id, "no such track");
    return;
  }
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "ok");
  obs_data_set_int(event, "id", id);
  protocol::send(event);
}

// Loudness and peak of the mix since a wall-clock instant: a clip's window, without decoding it again.
void Recorder::loudness(long long id, obs_data_t *params) {
  const double since = obs_data_get_double(params, "sinceWallMs");
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "loudness");
  obs_data_set_int(event, "id", id);
  set_db(event, "loudnessLufs", audio_.loudness_lufs(since));
  set_db(event, "peakDb", audio_.peak_dbfs(since));
  protocol::send(event);
}

void Recorder::audio_apps(long long id) {
  OBSDataArrayAutoRelease apps = obs_data_array_create();
  list_audio_apps(apps);
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "audio_apps");
  obs_data_set_int(event, "id", id);
  obs_data_set_array(event, "apps", apps);
  protocol::send(event);
}

void Recorder::release_session() {
  stop_masking();
  video_item_ = nullptr;
  hook_timeout_ms_ = 0;
  fallback_video_ = nullptr;
  screen_video_ = nullptr;
  file_changed_.Disconnect();
  hooked_.Disconnect();
  unhooked_.Disconnect();
  if (segments_.output) {
    obs_output_remove_packet_callback(segments_.output, on_packet, this);
  }
  for (OutputSlot *slot : {&segments_, &vod_}) {
    slot->start_signal.Disconnect();
    slot->stop_signal.Disconnect();
    slot->output = nullptr;
    slot->running = false;
  }
  obs_set_output_source(0, nullptr);
  video_encoder_ = nullptr;
  audio_.release();
  scene_ = nullptr;
  video_source_ = nullptr;
}

// Caller holds clock_mutex_. Mirrors a line of ffmpeg's segment list: sent once the segment is closed.
void Recorder::close_segment(double end_wall_ms) {
  if (segment_file_.empty() || segment_start_wall_ms_ == 0) {
    return;
  }
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "segment");
  obs_data_set_string(event, "file", segment_file_.c_str());
  obs_data_set_double(event, "startWallMs", segment_start_wall_ms_);
  obs_data_set_double(event, "endWallMs", end_wall_ms);
  protocol::send(event);
}

// Runs on the output thread. Maps file time to wall clock so DPM can place game events on the video.
void Recorder::on_packet(obs_output_t *, encoder_packet *pkt, encoder_packet_time *pkt_time, void *param) {
  auto *self = static_cast<Recorder *>(param);
  if (pkt->type != OBS_ENCODER_VIDEO) {
    return;
  }
  // Composition time: when libobs rendered this frame, i.e. the moment it shows.
  const double wall_ms =
      pkt_time ? obs_ns_to_wall_ms(pkt_time->cts) : obs_ns_to_wall_ms((uint64_t)pkt->sys_dts_usec * 1000);

  std::lock_guard lock(self->clock_mutex_);
  self->last_video_wall_ms_ = std::max(self->last_video_wall_ms_, wall_ms);
  if (!pkt->keyframe) {
    return;
  }
  self->last_keyframe_wall_ms_ = wall_ms;
  if (self->segment_start_wall_ms_ == 0) {
    self->segment_start_wall_ms_ = wall_ms;
  }

  const bool first = !self->anchored_;
  if (!first && ++self->keyframes_ % kKeyframesPerAnchorCheck != 0) {
    return;
  }
  self->anchored_ = true;

  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "anchor");
  obs_data_set_string(event, "kind", first ? "first" : "check");
  obs_data_set_int(event, "pts", pkt->pts);
  obs_data_set_int(event, "dts", pkt->dts);
  obs_data_set_double(event, "ptsSec", (double)pkt->pts * pkt->timebase_num / pkt->timebase_den);
  obs_data_set_double(event, "dtsWallMs", obs_ns_to_wall_ms((uint64_t)pkt->sys_dts_usec * 1000));
  obs_data_set_double(event, "wallMs", wall_ms);
  protocol::send(event);
}

// A split happens on the keyframe the packet callback saw last, so that keyframe opens the new file.
void Recorder::on_file_changed(void *param, calldata_t *cd) {
  auto *self = static_cast<Recorder *>(param);
  const char *next = calldata_string(cd, "next_file");
  std::lock_guard lock(self->clock_mutex_);
  self->close_segment(self->last_keyframe_wall_ms_);
  self->segment_file_ = next ? base_name(next) : "";
  self->segment_start_wall_ms_ = self->last_keyframe_wall_ms_;
}

// The ring writing means the recording is live; the replay output follows the same encoders.
void Recorder::on_output_start(void *param, calldata_t *) {
  auto *slot = static_cast<OutputSlot *>(param);
  if (slot == &slot->owner->segments_) {
    protocol::send_event("started");
  }
}

void Recorder::on_output_stop(void *param, calldata_t *cd) {
  auto *slot = static_cast<OutputSlot *>(param);
  Recorder *self = slot->owner;
  const long long code = calldata_int(cd, "code");
  if (slot == &self->segments_) {
    // The last segment ends one frame after its last picture, not at a nominal segment length.
    std::lock_guard lock(self->clock_mutex_);
    self->close_segment(self->last_video_wall_ms_ + (self->fps_ ? 1000.0 / self->fps_ : 0));
    self->segment_file_.clear();
  }

  // A non-zero code outside stop() means the output died on its own (disk full, encoder lost).
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "output_stopped");
  obs_data_set_string(event, "output", slot->name);
  obs_data_set_int(event, "code", code);
  if (const char *last = calldata_string(cd, "last_error")) {
    obs_data_set_string(event, "error", last);
  }
  protocol::send(event);

  std::lock_guard lock(stop_mutex);
  slot->running = false;
  stop_cv.notify_all();
}

void Recorder::on_hooked(void *param, calldata_t *cd) {
  static_cast<Recorder *>(param)->ever_hooked_ = true;
  OBSDataAutoRelease event = obs_data_create();
  obs_data_set_string(event, "event", "hooked");
  obs_data_set_string(event, "title", calldata_string(cd, "title"));
  obs_data_set_string(event, "class", calldata_string(cd, "class"));
  obs_data_set_string(event, "executable", calldata_string(cd, "executable"));
  protocol::send(event);
}

void Recorder::on_unhooked(void *, calldata_t *) {
  protocol::send_event("unhooked");
}
