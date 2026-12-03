#pragma once

namespace wgc_border {

// Whether Windows lets this process capture with WGC without the yellow border: needs the IsBorderRequired API
// (absent from Windows 10 21H2 and older) and the borderless access granted. Asked once, then cached.
bool removable();

}  // namespace wgc_border
