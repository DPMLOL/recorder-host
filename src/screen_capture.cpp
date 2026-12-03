#include "screen_capture.h"

#include <obs.h>
#include <util/platform.h>

#include <d3d11.h>
#include <dxgi1_5.h>
#include <wrl/client.h>

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace {

constexpr UINT kAcquireTimeoutMs = 100;
constexpr auto kReopenDelay = std::chrono::seconds(1);

// The output of `adapter` that shows `monitor`, if any.
ComPtr<IDXGIOutput> find_output(IDXGIAdapter *adapter, HMONITOR monitor, DXGI_OUTPUT_DESC &desc) {
  ComPtr<IDXGIOutput> output;
  for (UINT i = 0; adapter->EnumOutputs(i, output.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; i++) {
    if (output && SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor) {
      return output;
    }
  }
  return nullptr;
}

// BGRA only: on an HDR screen Windows tone-maps to SDR, which the CPU copy needs anyway.
HRESULT duplicate(IDXGIOutput *output, ID3D11Device *device, ComPtr<IDXGIOutputDuplication> &duplication) {
  ComPtr<IDXGIOutput5> output5;
  if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&output5)))) {
    const DXGI_FORMAT formats[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
    return output5->DuplicateOutput1(device, 0, 1, formats, &duplication);
  }
  ComPtr<IDXGIOutput1> output1;
  const HRESULT hr = output->QueryInterface(IID_PPV_ARGS(&output1));
  return FAILED(hr) ? hr : output1->DuplicateOutput(device, &duplication);
}

std::string adapter_name(IDXGIAdapter1 *adapter) {
  DXGI_ADAPTER_DESC1 desc{};
  adapter->GetDesc1(&desc);
  char name[128] = {};
  WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
  return name;
}

class Capture {
 public:
  Capture(obs_source_t *source, obs_data_t *settings) : source_(source) {
    monitor_ = reinterpret_cast<HMONITOR>(static_cast<intptr_t>(obs_data_get_int(settings, "monitor")));
    cursor_ = obs_data_get_bool(settings, "cursor");
    const long long fps = obs_data_get_int(settings, "fps");
    min_interval_ns_ = fps > 0 ? 1000000000ULL / static_cast<uint64_t>(fps) : 0;
    obs_source_set_async_unbuffered(source, true);
  }

  ~Capture() {
    request_stop();
    join();
    release_bitmap();
  }

  void show() {
    join();
    {
      std::lock_guard lock(push_mutex_);
      active_ = true;
    }
    {
      std::lock_guard lock(wake_mutex_);
      stop_ = false;
    }
    thread_ = std::thread([this] { run(); });
  }

  // Called on the graphics thread when the source is masked: no wait here, the thread exits on its own.
  void hide() {
    {
      std::lock_guard lock(push_mutex_);
      active_ = false;
      // Drops the last frame: shown again, the source stays empty until a frame taken after the return.
      obs_source_output_video(source_, nullptr);
    }
    request_stop();
  }

 private:
  void request_stop() {
    {
      std::lock_guard lock(wake_mutex_);
      stop_ = true;
    }
    wake_.notify_all();
  }

  void join() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }

  bool open() {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
      return false;
    }
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0; factory->EnumAdapters1(i, adapter.ReleaseAndGetAddressOf()) != DXGI_ERROR_NOT_FOUND; i++) {
      DXGI_OUTPUT_DESC desc;
      ComPtr<IDXGIOutput> output = find_output(adapter.Get(), monitor_, desc);
      if (!output) {
        continue;
      }
      ComPtr<ID3D11Device> device;
      ComPtr<ID3D11DeviceContext> context;
      HRESULT hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                     nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context);
      ComPtr<IDXGIOutputDuplication> duplication;
      if (SUCCEEDED(hr)) {
        hr = duplicate(output.Get(), device.Get(), duplication);
      }
      const std::string name = adapter_name(adapter.Get());
      if (FAILED(hr)) {
        if (hr != last_error_) {
          blog(LOG_WARNING, "[screen-capture] %s cannot duplicate the screen (%08lX)", name.c_str(), hr);
        }
        last_error_ = hr;
        continue;
      }
      blog(LOG_INFO, "[screen-capture] duplicating on %s, copied through the CPU", name.c_str());
      device_ = device;
      context_ = context;
      duplication_ = duplication;
      origin_ = POINT{desc.DesktopCoordinates.left, desc.DesktopCoordinates.top};
      last_error_ = S_OK;
      fresh_ = true;
      return true;
    }
    return false;
  }

  void close() {
    duplication_.Reset();
    staging_.Reset();
    context_.Reset();
    device_.Reset();
  }

  void run() {
    while (!stopped()) {
      if (!open()) {
        std::unique_lock lock(wake_mutex_);
        wake_.wait_for(lock, kReopenDelay, [this] { return stop_; });
        continue;
      }
      while (!stopped()) {
        DXGI_OUTDUPL_FRAME_INFO info;
        ComPtr<IDXGIResource> resource;
        const HRESULT hr = duplication_->AcquireNextFrame(kAcquireTimeoutMs, &info, &resource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
          continue;
        }
        if (FAILED(hr)) {
          // Access lost (mode change, secure desktop) or device removed: start again from the adapters.
          blog(LOG_INFO, "[screen-capture] duplication lost (%08lX), reopening", hr);
          break;
        }
        // A cursor-only update carries no new image: nothing to copy. The first frame (the desktop as it is) has
        // no present time either, and is copied. Copying is the cost here: never more often than the recording
        // frame rate, whatever the screen refresh rate.
        const uint64_t now = os_gettime_ns();
        if ((info.LastPresentTime.QuadPart != 0 && now - last_copy_ns_ >= min_interval_ns_ * 9 / 10) || fresh_) {
          last_copy_ns_ = now;
          ComPtr<ID3D11Texture2D> texture;
          if (SUCCEEDED(resource.As(&texture)) && copy(texture.Get())) {
            fresh_ = false;
          }
        }
        duplication_->ReleaseFrame();
      }
      close();
    }
    close();
  }

  bool stopped() {
    std::lock_guard lock(wake_mutex_);
    return stop_;
  }

  // False when the frame was not copied.
  bool copy(ID3D11Texture2D *texture) {
    D3D11_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);
    // On an HDR screen the first frame can come in 16-bit float although only BGRA was asked for: skipped.
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
      return false;
    }
    if (!staging_ || desc.Width != width_ || desc.Height != height_) {
      D3D11_TEXTURE2D_DESC staging = desc;
      staging.Usage = D3D11_USAGE_STAGING;
      staging.BindFlags = 0;
      staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      staging.MiscFlags = 0;
      staging.MipLevels = 1;
      staging.ArraySize = 1;
      staging_.Reset();
      if (FAILED(device_->CreateTexture2D(&staging, nullptr, &staging_)) || !make_bitmap(desc.Width, desc.Height)) {
        staging_.Reset();
        return false;
      }
      width_ = desc.Width;
      height_ = desc.Height;
    }
    context_->CopyResource(staging_.Get(), texture);
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (FAILED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
      return false;
    }
    const uint32_t row = width_ * 4;
    for (uint32_t y = 0; y < height_; y++) {
      memcpy(bits_ + y * row, static_cast<const uint8_t *>(mapped.pData) + y * mapped.RowPitch, row);
    }
    context_->Unmap(staging_.Get(), 0);
    if (cursor_) {
      draw_cursor();
    }

    obs_source_frame frame{};
    frame.data[0] = bits_;
    frame.linesize[0] = row;
    frame.width = width_;
    frame.height = height_;
    frame.format = VIDEO_FORMAT_BGRX;
    frame.timestamp = os_gettime_ns();
    std::lock_guard lock(push_mutex_);
    if (active_) {
      obs_source_output_video(source_, &frame);
    }
    return true;
  }

  // A DIB the frame is copied into, so GDI can draw any cursor (color, monochrome, animated) over it.
  bool make_bitmap(uint32_t width, uint32_t height) {
    release_bitmap();
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = static_cast<LONG>(width);
    info.bmiHeader.biHeight = -static_cast<LONG>(height);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    dc_ = CreateCompatibleDC(nullptr);
    void *bits = nullptr;
    bitmap_ = CreateDIBSection(dc_, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dc_ || !bitmap_) {
      release_bitmap();
      return false;
    }
    old_bitmap_ = SelectObject(dc_, bitmap_);
    bits_ = static_cast<uint8_t *>(bits);
    return true;
  }

  void release_bitmap() {
    if (dc_) {
      if (old_bitmap_) {
        SelectObject(dc_, old_bitmap_);
      }
      DeleteDC(dc_);
    }
    if (bitmap_) {
      DeleteObject(bitmap_);
    }
    dc_ = nullptr;
    bitmap_ = nullptr;
    old_bitmap_ = nullptr;
    bits_ = nullptr;
    width_ = height_ = 0;
  }

  void draw_cursor() {
    CURSORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetCursorInfo(&info) || !(info.flags & CURSOR_SHOWING) || !info.hCursor) {
      return;
    }
    if (info.hCursor != cursor_handle_) {
      ICONINFO icon{};
      if (!GetIconInfo(info.hCursor, &icon)) {
        return;
      }
      hotspot_ = POINT{static_cast<LONG>(icon.xHotspot), static_cast<LONG>(icon.yHotspot)};
      if (icon.hbmMask) {
        DeleteObject(icon.hbmMask);
      }
      if (icon.hbmColor) {
        DeleteObject(icon.hbmColor);
      }
      cursor_handle_ = info.hCursor;
    }
    DrawIconEx(dc_, info.ptScreenPos.x - hotspot_.x - origin_.x, info.ptScreenPos.y - hotspot_.y - origin_.y,
               info.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
    GdiFlush();
  }

  obs_source_t *source_;
  HMONITOR monitor_ = nullptr;
  bool cursor_ = true;

  std::thread thread_;
  std::mutex wake_mutex_;
  std::condition_variable wake_;
  bool stop_ = false;
  // Orders frames against hide(): no frame lands after the source was masked.
  std::mutex push_mutex_;
  bool active_ = false;

  // Capture thread only.
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<IDXGIOutputDuplication> duplication_;
  ComPtr<ID3D11Texture2D> staging_;
  POINT origin_{};
  HRESULT last_error_ = S_OK;
  bool fresh_ = false;
  uint64_t min_interval_ns_ = 0;
  uint64_t last_copy_ns_ = 0;
  uint32_t width_ = 0;
  uint32_t height_ = 0;
  HDC dc_ = nullptr;
  HBITMAP bitmap_ = nullptr;
  HGDIOBJ old_bitmap_ = nullptr;
  uint8_t *bits_ = nullptr;
  HCURSOR cursor_handle_ = nullptr;
  POINT hotspot_{};
};

}  // namespace

void screen_capture::register_source() {
  obs_source_info info{};
  info.id = kSourceId;
  info.type = OBS_SOURCE_TYPE_INPUT;
  info.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_DO_NOT_DUPLICATE;
  info.get_name = [](void *) { return "Screen capture (CPU copy)"; };
  info.create = [](obs_data_t *settings, obs_source_t *source) -> void * { return new Capture(source, settings); };
  info.destroy = [](void *data) { delete static_cast<Capture *>(data); };
  info.show = [](void *data) { static_cast<Capture *>(data)->show(); };
  info.hide = [](void *data) { static_cast<Capture *>(data)->hide(); };
  obs_register_source(&info);
}

HRESULT screen_capture::render_device_refusal(HMONITOR monitor) {
  obs_enter_graphics();
  auto *device = static_cast<ID3D11Device *>(gs_get_device_obj());
  HRESULT result = DXGI_ERROR_NOT_FOUND;
  ComPtr<IDXGIDevice> dxgi_device;
  ComPtr<IDXGIAdapter> adapter;
  if (device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgi_device))) &&
      SUCCEEDED(dxgi_device->GetAdapter(&adapter))) {
    DXGI_OUTPUT_DESC desc;
    if (ComPtr<IDXGIOutput> output = find_output(adapter.Get(), monitor, desc)) {
      ComPtr<IDXGIOutputDuplication> duplication;
      const HRESULT hr = duplicate(output.Get(), device, duplication);
      // Anything but the hybrid refusal is transient (secure desktop, too many duplications): OBS retries it.
      result = hr == DXGI_ERROR_UNSUPPORTED ? hr : S_OK;
    }
  }
  obs_leave_graphics();
  return result;
}
