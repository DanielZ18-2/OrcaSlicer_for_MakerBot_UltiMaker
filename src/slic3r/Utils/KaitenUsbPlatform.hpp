#ifndef slic3r_KaitenUsbPlatform_hpp_
#define slic3r_KaitenUsbPlatform_hpp_

// MakerBot / UltiMaker Fork - internal: native USB access of the platforms
// that have no sysfs/usbfs (KaitenUsbWin.cpp, KaitenUsbMac.cpp).

#include "KaitenUsb.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r {
namespace kaiten_usb_native {

// Implemented per platform; not called on Linux.
std::vector<KaitenUsbDeviceInfo>    enumerate();
std::unique_ptr<KaitenUsbTransport> make_transport(const KaitenUsbDeviceInfo& dev);

// Windows device interface path "\\?\usb#vid_23c1&pid_0006#<instance>#{guid}":
// product id and the last four characters of the instance id, which is the
// serial number when the device has one. Plain string work, tested on Linux.
bool parse_windows_path(const std::string& path, uint16_t& pid, std::string& serial_tail);

} // namespace kaiten_usb_native
} // namespace Slic3r

#endif // slic3r_KaitenUsbPlatform_hpp_
