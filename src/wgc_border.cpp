#include "wgc_border.h"

#include <thread>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Security.Authorization.AppCapabilityAccess.h>

namespace {

bool query() {
  bool removable = false;
  // On a thread of its own: waiting on the request is forbidden on an STA, and the caller's apartment is libobs's.
  std::thread([&] {
    try {
      winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
      return;
    }
    try {
      using namespace winrt::Windows;
      if (Foundation::Metadata::ApiInformation::IsPropertyPresent(L"Windows.Graphics.Capture.GraphicsCaptureSession",
                                                                  L"IsBorderRequired")) {
        const auto status =
            Graphics::Capture::GraphicsCaptureAccess::RequestAccessAsync(
                Graphics::Capture::GraphicsCaptureAccessKind::Borderless)
                .get();
        removable = status == Security::Authorization::AppCapabilityAccess::AppCapabilityAccessStatus::Allowed;
      }
    } catch (...) {
    }
    winrt::uninit_apartment();
  }).join();
  return removable;
}

}  // namespace

bool wgc_border::removable() {
  static const bool value = query();
  return value;
}
