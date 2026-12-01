// MakerBot / UltiMaker Fork - Wi-Fi setup over USB for Birdwing printers.
// See KaitenUsb.hpp for the protocol rules this file keeps.

#include "KaitenUsb.hpp"
#include "KaitenUsbPlatform.hpp"

#include <boost/asio.hpp>
#include <boost/filesystem.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <random>
#include <set>
#include <sstream>

#if defined(__linux__)
#  include <fcntl.h>
#  include <poll.h>
#  include <sys/ioctl.h>
#  include <unistd.h>
#  include <linux/usbdevice_fs.h>
#endif

namespace Slic3r {

// -- Errors ---------------------------------------------------------------------
// The words below are those of the places that make the texts: the
// session (call(): "timeout", "USB write failed: "), the Linux transport
// ("USB read keeps failing: ") and all three transports ("USB device
// disconnected", "USB write timeout"). They stay plain literals there.

KaitenUsbErrorKind kaiten_usb_error_kind(const std::string& error, std::string& detail)
{
    detail.clear();
    auto starts = [&error, &detail](const char* prefix) {
        const size_t n = std::strlen(prefix);
        if (error.compare(0, n, prefix) != 0)
            return false;
        detail = error.substr(n);
        return true;
    };
    if (error == "timeout")
        return KaitenUsbErrorKind::NoAnswer;
    if (error == "USB device disconnected")
        return KaitenUsbErrorKind::Disconnected;
    if (error == "USB write timeout")
        return KaitenUsbErrorKind::WriteTimeout;
    if (starts("USB write failed: "))
        return KaitenUsbErrorKind::WriteFailed;
    if (starts("USB read keeps failing: "))
        return KaitenUsbErrorKind::ReadFailing;
    return KaitenUsbErrorKind::Other;
}

// -- Framing ------------------------------------------------------------------

static constexpr size_t CAMERA_FRAME_HEADER = 16;

KaitenJsonFramer::KaitenJsonFramer(size_t max_message) : m_max(max_message) {}

void KaitenJsonFramer::reset()
{
    m_buffer.clear();
    m_depth     = 0;
    m_in_string = false;
    m_escaped   = false;
    m_raw_header = false;
    m_raw_header_bytes.clear();
    m_raw_left  = 0;
}

void KaitenJsonFramer::skip_camera_frame()
{
    m_raw_header = true;
    m_raw_header_bytes.clear();
    m_raw_left = 0;
}

// A camera_frame notification is followed by raw bytes (usb_daemon
// PrinterReceiver.py). Cheap test first, parse only when the word occurs.
static bool is_camera_frame_notification(const std::string& text)
{
    if (text.find("camera_frame") == std::string::npos)
        return false;
    const nlohmann::json j = nlohmann::json::parse(text, nullptr, false);
    return j.is_object() && j.contains("method") && j["method"].is_string() &&
           j["method"].get<std::string>() == "camera_frame" && !j.contains("id");
}

bool KaitenJsonFramer::feed(const char* data, size_t len, std::vector<std::string>& out)
{
    bool ok = true;
    size_t i = 0;
    while (i < len) {
        if (m_raw_header) {
            m_raw_header_bytes.push_back(data[i++]);
            if (m_raw_header_bytes.size() == CAMERA_FRAME_HEADER) {
                const auto* h = reinterpret_cast<const unsigned char*>(m_raw_header_bytes.data());
                const size_t total = (size_t(h[0]) << 24) | (size_t(h[1]) << 16) | (size_t(h[2]) << 8) | size_t(h[3]);
                m_raw_left   = total > CAMERA_FRAME_HEADER ? total - CAMERA_FRAME_HEADER : 0;
                m_raw_header = false;
                m_raw_header_bytes.clear();
            }
            continue;
        }
        if (m_raw_left > 0) {
            const size_t n = std::min(m_raw_left, len - i);
            m_raw_left -= n;
            i += n;
            continue;
        }
        const char c = data[i++];
        if (m_depth == 0) {
            // Between messages: wait for the next object or array, drop the rest.
            if (c == '{' || c == '[') {
                m_buffer.assign(1, c);
                m_depth     = 1;
                m_in_string = false;
                m_escaped   = false;
            }
            continue;
        }
        m_buffer.push_back(c);
        if (m_buffer.size() > m_max) {
            reset();
            ok = false;
            continue;
        }
        if (m_in_string) {
            if (m_escaped)
                m_escaped = false;
            else if (c == '\\')
                m_escaped = true;
            else if (c == '"')
                m_in_string = false;
            continue;
        }
        if (c == '"')
            m_in_string = true;
        else if (c == '{' || c == '[')
            ++m_depth;
        else if (c == '}' || c == ']') {
            if (--m_depth == 0) {
                const bool camera = is_camera_frame_notification(m_buffer);
                out.emplace_back(std::move(m_buffer));
                m_buffer.clear();
                if (camera)
                    skip_camera_frame();
            }
        }
    }
    return ok;
}

// -- Models ---------------------------------------------------------------------
// Product ids: firmware etc/init.d/S15usb (0x0004/5/6), MakerBot Desktop
// conveyor/machine/port/usb.py (0x0004/5/6/8/B and the unknown range),
// MakerBot Print 4.10.1 USB support (launchd services replicator_5, z18_6,
// mini_8, replicator_b, fire_e, lava_f).

std::string kaiten_usb_model_name(uint16_t pid)
{
    switch (pid) {
    case 0x0004: return "MakerBot Replicator Mini";
    case 0x0005: return "MakerBot Replicator (5th Gen)";
    case 0x0006: return "MakerBot Replicator Z18";
    case 0x0008: return "MakerBot Replicator Mini+";
    case 0x000B: return "MakerBot Replicator+";
    case 0x000E: return "MakerBot Method";
    case 0x000F: return "MakerBot Method X";
    default:     return "";
    }
}

bool kaiten_usb_is_kaiten_pid(uint16_t pid)
{
    if (!kaiten_usb_model_name(pid).empty())
        return true;
    return pid > 0x000B && pid < 0x1000;
}

bool kaiten_usb_is_untested_pid(uint16_t pid)
{
    return pid != 0x0004 && pid != 0x0005 && pid != 0x0006 && pid != 0x0008 && pid != 0x000B;
}

bool kaiten_usb_platform_supported()
{
#if defined(__linux__) || defined(_WIN32) || defined(__APPLE__)
    return true;
#else
    return false;
#endif
}

bool kaiten_usb_platform_tested()
{
#if defined(__linux__)
    return true;
#else
    return false;
#endif
}

bool kaiten_usb_makerbot_service_active(const std::string& dir)
{
    namespace bfs = boost::filesystem;
    bfs::path root;
    if (!dir.empty()) {
        root = bfs::path(dir);
    } else {
#if defined(_WIN32)
        if (const wchar_t* base = _wgetenv(L"LOCALAPPDATA"))
            root = bfs::path(base) / "Makerbot" / "makerbot-desktop";
#elif defined(__APPLE__)
        root = bfs::path("/tmp/makerbot-usb-daemon");
#endif
    }
    if (root.empty())
        return false;
    boost::system::error_code ec;
    const std::time_t         now = std::time(nullptr);
    for (bfs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path().filename().string().rfind(".mbd-9153-", 0) != 0)
            continue;
        const std::time_t touched = bfs::last_write_time(it->path(), ec);
        if (!ec && now - touched < 10)
            return true;
        ec.clear();
    }
    return false;
}

std::string kaiten_usb_udev_rule()
{
    return "SUBSYSTEM==\"usb\", ENV{DEVTYPE}==\"usb_device\", ATTR{idVendor}==\"23c1\", "
           "ATTR{idProduct}==\"0004|0005|0006|0008|000b|000e|000f\", TAG+=\"uaccess\"";
}

std::string kaiten_usb_udev_commands()
{
    return "echo '" + kaiten_usb_udev_rule() + "' | sudo tee /etc/udev/rules.d/71-makerbot-birdwing.rules\n"
           "sudo udevadm control --reload-rules\n"
           "sudo udevadm trigger --subsystem-match=usb --attr-match=idVendor=23c1\n";
}

std::string kaiten_usb_group_commands()
{
    return "sudo usermod -aG lp \"$USER\"\n";
}

// -- Devices --------------------------------------------------------------------

namespace kaiten_usb_native {

bool parse_windows_path(const std::string& path, uint16_t& pid, std::string& serial_tail)
{
    std::string p = path;
    std::transform(p.begin(), p.end(), p.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    const size_t v = p.find("#vid_23c1&pid_");
    if (v == std::string::npos || p.size() < v + 18)
        return false;
    const std::string hex = p.substr(v + 14, 4);
    if (!std::all_of(hex.begin(), hex.end(), [](unsigned char c) { return std::isxdigit(c) != 0; }))
        return false;
    if (p.size() > v + 18 && p[v + 18] != '#' && p[v + 18] != '&')
        return false;
    pid = uint16_t(std::strtoul(hex.c_str(), nullptr, 16));
    serial_tail.clear();
    const size_t a = p.find('#', v + 1);
    if (a == std::string::npos)
        return true;
    const size_t      b    = p.find('#', a + 1);
    const std::string inst = p.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1);
    // Without a serial number Windows makes up an instance id with '&'.
    if (inst.size() >= 4 && inst.find('&') == std::string::npos) {
        serial_tail = inst.substr(inst.size() - 4);
        std::transform(serial_tail.begin(), serial_tail.end(), serial_tail.begin(),
                       [](unsigned char c) { return char(std::toupper(c)); });
    }
    return true;
}

} // namespace kaiten_usb_native

#if defined(__linux__)
namespace {

namespace bfs = boost::filesystem;

bool read_text(const bfs::path& p, std::string& out)
{
    std::ifstream f(p.string());
    if (!f)
        return false;
    std::getline(f, out);
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back())))
        out.pop_back();
    return true;
}

bool read_number(const bfs::path& p, int base, long& out)
{
    std::string s;
    if (!read_text(p, s) || s.empty())
        return false;
    char* end = nullptr;
    errno     = 0;
    out       = std::strtol(s.c_str(), &end, base);
    return errno == 0 && end != s.c_str();
}

struct InterfaceInfo
{
    int           number { -1 };
    int           cls { -1 };
    unsigned char ep_in { 0 };
    unsigned char ep_out { 0 };
    int           max_packet_out { 0 }; // 0: sysfs gave no wMaxPacketSize
    std::string   driver;
};

InterfaceInfo read_interface(const bfs::path& dir)
{
    InterfaceInfo info;
    long v = 0;
    if (read_number(dir / "bInterfaceNumber", 16, v)) info.number = int(v);
    if (read_number(dir / "bInterfaceClass", 16, v))  info.cls    = int(v);
    boost::system::error_code ec;
    for (bfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.rfind("ep_", 0) != 0 || name == "ep_00")
            continue;
        std::string type, direction;
        long addr = 0, mps = 0;
        if (!read_text(it->path() / "type", type) || type != "Bulk")
            continue;
        if (!read_number(it->path() / "bEndpointAddress", 16, addr))
            continue;
        read_text(it->path() / "direction", direction);
        const bool in = (direction == "in") || (direction.empty() && (addr & 0x80));
        if (in) {
            if (info.ep_in == 0) info.ep_in = static_cast<unsigned char>(addr);
        } else if (info.ep_out == 0) {
            info.ep_out = static_cast<unsigned char>(addr);
            if (read_number(it->path() / "wMaxPacketSize", 16, mps) && mps > 0)
                info.max_packet_out = int(mps);
        }
    }
    const bfs::path drv = dir / "driver";
    if (bfs::is_symlink(drv, ec))
        info.driver = bfs::read_symlink(drv, ec).filename().string();
    return info;
}

} // namespace
#endif

std::vector<KaitenUsbDeviceInfo> kaiten_usb_enumerate(const std::string& sysfs_root, const std::string& dev_root)
{
    std::vector<KaitenUsbDeviceInfo> result;
#if defined(__linux__)
    const bfs::path root = sysfs_root.empty() ? bfs::path("/sys/bus/usb/devices") : bfs::path(sysfs_root);
    const std::string dev = dev_root.empty() ? std::string("/dev/bus/usb") : dev_root;
    boost::system::error_code ec;
    for (bfs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.find(':') != std::string::npos || name.rfind("usb", 0) == 0)
            continue; // interfaces and root hubs
        long vid = 0, pid = 0, bus = 0, devnum = 0;
        if (!read_number(it->path() / "idVendor", 16, vid) || vid != KAITEN_USB_VID)
            continue;
        if (!read_number(it->path() / "idProduct", 16, pid) || !kaiten_usb_is_kaiten_pid(uint16_t(pid)))
            continue;
        KaitenUsbDeviceInfo info;
        info.locator = name;
        info.vid     = uint16_t(vid);
        info.pid     = uint16_t(pid);
        info.model   = kaiten_usb_model_name(info.pid);
        if (info.model.empty()) {
            char buf[32];
            std::snprintf(buf, sizeof(buf), "USB 23C1:%04X", unsigned(info.pid));
            info.model = buf;
        }
        std::string serial;
        if (read_text(it->path() / "serial", serial) && serial.size() >= 4)
            info.serial_tail = serial.substr(serial.size() - 4);
        if (read_number(it->path() / "busnum", 10, bus) && read_number(it->path() / "devnum", 10, devnum)) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "/%03ld/%03ld", bus, devnum);
            info.node = dev + buf;
        }
        // Prefer the printer-class interface (07); otherwise any interface
        // with one bulk IN and one bulk OUT (usb_daemon also takes class 02).
        InterfaceInfo best;
        for (bfs::directory_iterator jt(root, ec), jend; !ec && jt != jend; jt.increment(ec)) {
            const std::string iname = jt->path().filename().string();
            if (iname.rfind(name + ":", 0) != 0)
                continue;
            const InterfaceInfo cand = read_interface(jt->path());
            if (cand.ep_in == 0 || cand.ep_out == 0)
                continue;
            if (best.number < 0 || (cand.cls == 7 && best.cls != 7))
                best = cand;
        }
        ec.clear();
        info.interface_number = best.number;
        info.interface_class  = best.cls;
        info.ep_in            = best.ep_in;
        info.ep_out           = best.ep_out;
        info.max_packet_out   = best.max_packet_out;
        info.kernel_driver    = best.driver;
        info.accessible       = !info.node.empty() && ::access(info.node.c_str(), R_OK | W_OK) == 0;
        result.push_back(std::move(info));
    }
    std::sort(result.begin(), result.end(),
              [](const KaitenUsbDeviceInfo& a, const KaitenUsbDeviceInfo& b) { return a.locator < b.locator; });
#elif defined(_WIN32) || defined(__APPLE__)
    (void) sysfs_root;
    (void) dev_root;
    result = kaiten_usb_native::enumerate();
#else
    (void) sysfs_root;
    (void) dev_root;
#endif
    return result;
}

// -- Linux transport (usbfs) ----------------------------------------------------
// No library: the ioctls of /dev/bus/usb. Two bulk IN URBs stay queued all
// the time, so nothing the printer sends is lost to a read timeout. OUT goes
// as one synchronous bulk transfer. The kernel printer driver (usblp) is
// detached for the session and attached again afterwards. Never a USB reset:
// kaiten would lose its USB client until the printer restarts.

#if defined(__linux__)
namespace {

class LinuxUsbfsTransport : public KaitenUsbTransport
{
public:
    explicit LinuxUsbfsTransport(KaitenUsbDeviceInfo dev) : m_dev(std::move(dev)) {}
    ~LinuxUsbfsTransport() override { close(); }

    bool open(std::string& error, OpenError& kind) override
    {
        kind = OpenError::None;
        if (!m_dev.usable() || m_dev.node.empty()) {
            kind  = OpenError::Other;
            error = "no usable USB interface";
            return false;
        }
        m_fd = ::open(m_dev.node.c_str(), O_RDWR | O_CLOEXEC);
        if (m_fd < 0) {
            const int e = errno;
            kind  = (e == EACCES || e == EPERM) ? OpenError::Permission :
                    (e == ENOENT || e == ENODEV) ? OpenError::Gone : OpenError::Other;
            error = std::string("open ") + m_dev.node + ": " + std::strerror(e);
            return false;
        }
        const unsigned int ifno = unsigned(m_dev.interface_number);
        std::string driver;
        {
            usbdevfs_getdriver gd {};
            gd.interface = ifno;
            if (::ioctl(m_fd, USBDEVFS_GETDRIVER, &gd) == 0)
                driver = gd.driver;
        }
        bool claimed = false;
        int  e       = 0;
        for (int attempt = 0; attempt < 6 && !claimed; ++attempt) {
            usbdevfs_disconnect_claim dc {};
            dc.interface = ifno;
            dc.flags     = USBDEVFS_DISCONNECT_CLAIM_EXCEPT_DRIVER;
            std::strncpy(dc.driver, "usbfs", sizeof(dc.driver) - 1);
            if (::ioctl(m_fd, USBDEVFS_DISCONNECT_CLAIM, &dc) == 0) {
                claimed = true;
                break;
            }
            e = errno;
            if (e == ENOTTY || e == EINVAL) {
                // Kernel without DISCONNECT_CLAIM: detach, then claim.
                if (!driver.empty() && driver != "usbfs") {
                    usbdevfs_ioctl ic {};
                    ic.ifno       = int(ifno);
                    ic.ioctl_code = USBDEVFS_DISCONNECT;
                    ic.data       = nullptr;
                    ::ioctl(m_fd, USBDEVFS_IOCTL, &ic);
                }
                unsigned int i = ifno;
                if (::ioctl(m_fd, USBDEVFS_CLAIMINTERFACE, &i) == 0) {
                    claimed = true;
                    break;
                }
                e = errno;
            }
            if (e != EBUSY)
                break;
            // Busy: often the printing system (CUPS) probing the new device.
            std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        if (!claimed) {
            kind  = e == EBUSY ? OpenError::Busy :
                    (e == EPERM || e == EACCES) ? OpenError::Permission :
                    e == ENODEV ? OpenError::Gone : OpenError::Other;
            error = std::string("claim interface: ") + std::strerror(e);
            ::close(m_fd);
            m_fd = -1;
            return false;
        }
        m_claimed     = true;
        m_read_errors = KaitenReadErrorBudget();
        if (!driver.empty() && driver != "usbfs")
            m_detached_driver = driver;
        for (Urb& u : m_urbs) {
            u.buf.assign(URB_SIZE, 0);
            if (!submit(u, error)) {
                kind = OpenError::Other;
                close();
                return false;
            }
        }
        return true;
    }

    bool write(const std::string& data, int timeout_ms, std::string& error) override
    {
        if (m_fd < 0) {
            error = "not open";
            return false;
        }
        usbdevfs_bulktransfer bt {};
        bt.ep      = m_dev.ep_out;
        bt.len     = unsigned(data.size());
        bt.timeout = unsigned(timeout_ms);
        bt.data    = const_cast<char*>(data.data());
        const int r = ::ioctl(m_fd, USBDEVFS_BULK, &bt);
        if (r < 0) {
            const int e = errno;
            error = e == ETIMEDOUT ? std::string("USB write timeout") : std::string("USB write: ") + std::strerror(e);
            return false;
        }
        if (size_t(r) != data.size()) {
            error = "USB short write";
            return false;
        }
        return true;
    }

    size_t max_packet_out() const override
    {
        return m_dev.max_packet_out > 0 ? size_t(m_dev.max_packet_out) : 64; // wMaxPacketSize from sysfs
    }

    bool read(std::string& out, int timeout_ms, std::string& error) override
    {
        if (m_fd < 0) {
            error = "not open";
            return false;
        }
        pollfd p {};
        p.fd     = m_fd;
        p.events = POLLOUT; // usbfs: a completed URB is waiting
        const int r = ::poll(&p, 1, timeout_ms);
        if (r < 0) {
            if (errno == EINTR)
                return true;
            error = std::string("poll: ") + std::strerror(errno);
            return false;
        }
        if (r == 0)
            return true;
        for (;;) {
            usbdevfs_urb* done = nullptr;
            if (::ioctl(m_fd, USBDEVFS_REAPURBNDELAY, &done) < 0) {
                const int e = errno;
                if (e == EAGAIN)
                    break;
                error = e == ENODEV ? std::string("USB device disconnected") : std::string("reap: ") + std::strerror(e);
                return false;
            }
            Urb* u = static_cast<Urb*>(done->usercontext);
            u->submitted = false;
            const int st = done->status;
            if (st == 0) {
                out.append(reinterpret_cast<const char*>(u->buf.data()), size_t(std::max(0, done->actual_length)));
            } else if (st == -ENOENT || st == -ECONNRESET) {
                continue; // discarded on purpose
            } else if (st == -ENODEV || st == -ESHUTDOWN) {
                error = "USB device disconnected";
                return false;
            } else if (st == -EPIPE) {
                unsigned int ep = m_dev.ep_in;
                ::ioctl(m_fd, USBDEVFS_CLEAR_HALT, &ep);
            } else if (done->actual_length > 0) {
                out.append(reinterpret_cast<const char*>(u->buf.data()), size_t(done->actual_length));
            }
            // A pipe that fails every resubmission (-EPROTO, -EILSEQ, ...)
            // ends the session with this message instead of spinning here.
            if (!m_read_errors.note(st == 0)) {
                error = std::string("USB read keeps failing: ") + std::strerror(-st);
                return false;
            }
            if (!submit(*u, error))
                return false;
        }
        if ((p.revents & (POLLHUP | POLLERR)) != 0) {
            error = "USB device disconnected";
            return false;
        }
        return true;
    }

    void close() override
    {
        if (m_fd < 0)
            return;
        bool pending = false;
        for (Urb& u : m_urbs)
            if (u.submitted) {
                ::ioctl(m_fd, USBDEVFS_DISCARDURB, u.urb.get());
                pending = true;
            }
        const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
        while (pending && std::chrono::steady_clock::now() < until) {
            pollfd p {};
            p.fd     = m_fd;
            p.events = POLLOUT;
            ::poll(&p, 1, 20);
            usbdevfs_urb* done = nullptr;
            while (::ioctl(m_fd, USBDEVFS_REAPURBNDELAY, &done) == 0)
                static_cast<Urb*>(done->usercontext)->submitted = false;
            pending = std::any_of(std::begin(m_urbs), std::end(m_urbs), [](const Urb& u) { return u.submitted; });
        }
        const unsigned int ifno = unsigned(m_dev.interface_number);
        if (m_claimed) {
            unsigned int i = ifno;
            ::ioctl(m_fd, USBDEVFS_RELEASEINTERFACE, &i);
            m_claimed = false;
        }
        if (!m_detached_driver.empty()) {
            usbdevfs_ioctl ic {};
            ic.ifno       = int(ifno);
            ic.ioctl_code = USBDEVFS_CONNECT;
            ic.data       = nullptr;
            ::ioctl(m_fd, USBDEVFS_IOCTL, &ic);
            m_detached_driver.clear();
        }
        ::close(m_fd); // the kernel kills URBs still queued before it returns
        m_fd = -1;
        for (Urb& u : m_urbs)
            u.submitted = false;
    }

private:
    static constexpr int URB_SIZE = 16384; // a multiple of 512: no overflow on long messages

    struct Urb
    {
        // usbdevfs_urb ends in a flexible array (iso packets), so it lives
        // on its own allocation.
        std::unique_ptr<usbdevfs_urb> urb { new usbdevfs_urb() };
        std::vector<unsigned char>    buf;
        bool                          submitted { false };
    };

    bool submit(Urb& u, std::string& error)
    {
        usbdevfs_urb* urb = u.urb.get();
        std::memset(urb, 0, sizeof(*urb));
        urb->type          = USBDEVFS_URB_TYPE_BULK;
        urb->endpoint      = m_dev.ep_in;
        urb->buffer        = u.buf.data();
        urb->buffer_length = URB_SIZE;
        urb->usercontext   = &u;
        if (::ioctl(m_fd, USBDEVFS_SUBMITURB, urb) < 0) {
            const int e = errno;
            error = e == ENODEV ? std::string("USB device disconnected") : std::string("submit: ") + std::strerror(e);
            return false;
        }
        u.submitted = true;
        return true;
    }

    KaitenUsbDeviceInfo m_dev;
    int                 m_fd { -1 };
    bool                  m_claimed { false };
    std::string           m_detached_driver;
    Urb                   m_urbs[2];
    KaitenReadErrorBudget m_read_errors;
};

} // namespace
#endif

std::unique_ptr<KaitenUsbTransport> kaiten_usb_make_transport(const KaitenUsbDeviceInfo& dev)
{
#if defined(__linux__)
    return std::make_unique<LinuxUsbfsTransport>(dev);
#elif defined(_WIN32) || defined(__APPLE__)
    return kaiten_usb_native::make_transport(dev);
#else
    (void) dev;
    return nullptr;
#endif
}

// -- Requests -------------------------------------------------------------------

static bool has_path_param(const nlohmann::json& params)
{
    if (params.is_array())
        return !params.empty() && params[0].is_string() && !params[0].get<std::string>().empty();
    if (params.is_object()) {
        auto it = params.find("path");
        return it != params.end() && it->is_string() && !it->get<std::string>().empty();
    }
    return false;
}

// add_local_auth only for the account of Orca Slicer and with a secret of
// kaiten_make_client_secret().
static bool pairing_params_ok(const nlohmann::json& params)
{
    const nlohmann::json* user   = nullptr;
    const nlohmann::json* secret = nullptr;
    if (params.is_array() && params.size() == 2) {
        user   = &params[0];
        secret = &params[1];
    } else if (params.is_object() && params.size() == 2 && params.contains("username") && params.contains("local_secret")) {
        user   = &params["username"];
        secret = &params["local_secret"];
    } else {
        return false;
    }
    return user->is_string() && user->get<std::string>() == KAITEN_PAIRING_USERNAME && secret->is_string() &&
           kaiten_client_secret_valid(secret->get<std::string>());
}

bool kaiten_usb_method_allowed(const std::string& method, const nlohmann::json& params, std::string& why)
{
    // Deliberately NOT here: update_mac_address, set_keys, record_serial_dict,
    // get_unique_identifiers (kaiten/usb.py UsbMethods), wifi_reset (deletes
    // every stored network), wifi_disconnect/wifi_forget without path, the
    // debug calls and everything that moves the machine.
    static const std::set<std::string> plain = { "handshake", "ping", "network_state", "wifi_scan", "wifi_enable",
                                                 "get_authorized" };
    if (!params.is_null() && !params.is_array() && !params.is_object()) {
        why = "params must be an array or an object";
        return false;
    }
    if (plain.count(method))
        return true;
    if (method == "wifi_connect" || method == "wifi_forget") {
        if (has_path_param(params))
            return true;
        why = method + " needs a network path";
        return false;
    }
    if (method == "add_local_auth") {
        if (pairing_params_ok(params))
            return true;
        why = "add_local_auth only for the Orca Slicer account";
        return false;
    }
    why = "method not allowed over USB: " + method;
    return false;
}

std::string kaiten_usb_build_request(long long id, const std::string& method, const nlohmann::json& params)
{
    nlohmann::json req = { { "jsonrpc", "2.0" }, { "method", method }, { "id", id } };
    req["params"] = params.is_null() ? nlohmann::json::object() : params;
    // ensure_ascii: kaiten's reader breaks on a UTF-8 character split over
    // two USB reads, so nothing but ASCII goes out.
    std::string s = req.dump(-1, ' ', true, nlohmann::json::error_handler_t::replace);
    // A transfer that ends with a full packet does not end for the printer's
    // gadget (it waits for a short packet). Packets are 64 bytes at full
    // speed and 512 at high speed: no request is a multiple of 64.
    if (s.size() % 64 == 0)
        s.push_back(' ');
    return s;
}

// -- Results --------------------------------------------------------------------

static std::string str_field(const nlohmann::json& j, const char* key)
{
    auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : std::string();
}

bool kaiten_parse_network_state(const nlohmann::json& result, KaitenNetworkState& out)
{
    out = KaitenNetworkState();
    if (!result.is_object() || !result.contains("state") || !result["state"].is_string())
        return false;
    out.state = result["state"].get<std::string>();
    out.wifi  = str_field(result, "wifi");
    out.ip    = str_field(result, "ip");
    out.name  = str_field(result, "name");
    auto t    = result.find("tethering");
    out.tethering = t != result.end() && t->is_boolean() && t->get<bool>();
    out.valid = true;
    return true;
}

std::vector<KaitenWifiNetwork> kaiten_parse_wifi_scan(const nlohmann::json& result)
{
    std::vector<KaitenWifiNetwork> nets;
    if (!result.is_array())
        return nets;
    for (const auto& e : result) {
        if (!e.is_object())
            continue;
        KaitenWifiNetwork n;
        n.path     = str_field(e, "path");
        n.name     = str_field(e, "name");
        n.password = str_field(e, "password");
        auto s     = e.find("strength");
        if (s != e.end() && s->is_number())
            n.strength = std::max(0, std::min(100, s->get<int>()));
        if (n.path.empty() || n.name.empty())
            continue; // hidden networks are not offered (yet)
        auto same = std::find_if(nets.begin(), nets.end(), [&](const KaitenWifiNetwork& o) { return o.name == n.name; });
        if (same == nets.end())
            nets.push_back(std::move(n));
        else if (n.strength > same->strength)
            *same = std::move(n);
    }
    std::stable_sort(nets.begin(), nets.end(), [](const KaitenWifiNetwork& a, const KaitenWifiNetwork& b) {
        return a.strength != b.strength ? a.strength > b.strength : a.name < b.name;
    });
    return nets;
}

int kaiten_response_error_code(const nlohmann::json& response)
{
    if (!response.is_object())
        return -1;
    auto it = response.find("error");
    if (it == response.end() || it->is_null())
        return 0;
    if (it->is_object()) {
        auto c = it->find("code");
        if (c != it->end() && c->is_number_integer())
            return c->get<int>();
    }
    return -1;
}

std::string kaiten_response_error_message(const nlohmann::json& response)
{
    if (!response.is_object())
        return "invalid response";
    auto it = response.find("error");
    if (it == response.end() || it->is_null())
        return "";
    if (!it->is_object())
        return it->dump();
    std::string msg = str_field(*it, "message");
    auto d = it->find("data");
    if (d != it->end() && !d->is_null())
        msg += (msg.empty() ? "" : ": ") + (d->is_string() ? d->get<std::string>() : d->dump());
    return msg;
}

bool kaiten_wifi_password_plausible(const std::string& pw)
{
    if (pw.size() == 64)
        return std::all_of(pw.begin(), pw.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
    if (pw.size() < 8 || pw.size() > 63)
        return false;
    return std::all_of(pw.begin(), pw.end(), [](unsigned char c) { return c >= 0x20 && c < 0x7f; });
}

void kaiten_wipe(std::string& s)
{
    volatile char* p = s.empty() ? nullptr : &s[0];
    for (size_t i = 0; p && i < s.size(); ++i)
        p[i] = 0;
    s.clear();
}

// -- Pairing over USB (B13) -------------------------------------------------------

std::string kaiten_make_client_secret()
{
    static const char                  chars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::random_device                 rd;
    std::uniform_int_distribution<int> pick(0, 35);
    std::string                        secret = "orca_";
    for (int i = 0; i < 16; ++i)
        secret += chars[pick(rd)];
    return secret;
}

bool kaiten_client_secret_valid(const std::string& secret)
{
    return secret.size() == 21 && secret.compare(0, 5, "orca_") == 0 &&
           std::all_of(secret.begin() + 5, secret.end(),
                       [](unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); });
}

bool kaiten_local_code_plausible(const std::string& code)
{
    return code.size() >= 16 && code.size() <= 128 &&
           std::all_of(code.begin(), code.end(), [](unsigned char c) { return c < 0x80 && std::isalnum(c) != 0; });
}

bool kaiten_parse_authorized(const nlohmann::json& result, KaitenAuthSummary& out)
{
    out = KaitenAuthSummary();
    if (!result.is_array())
        return false;
    for (const nlohmann::json& account : result) {
        if (!account.is_object())
            continue;
        ++out.accounts;
        const auto user  = account.find("username");
        const auto count = account.find("local_auth_count");
        if (user != account.end() && user->is_string() && user->get<std::string>() == KAITEN_PAIRING_USERNAME &&
            count != account.end() && count->is_number_integer())
            out.orca_local_auths += count->get<int>();
    }
    out.valid = true;
    return true;
}

// -- Session --------------------------------------------------------------------

KaitenUsbSession::KaitenUsbSession(std::unique_ptr<KaitenUsbTransport> transport)
    : m_transport(std::move(transport))
{
    // Ids from a fresh random range: an answer that was still queued in the
    // printer from an earlier session can never match a new request.
    std::random_device rd;
    m_next_id = std::uniform_int_distribution<long long>(100000, 900000)(rd);
    m_last_message = std::chrono::steady_clock::now();
}

KaitenUsbSession::~KaitenUsbSession() { stop(); }

void KaitenUsbSession::set_notification_callback(NotificationFn fn)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_notify = std::move(fn);
}

void KaitenUsbSession::set_log_sink(LogFn fn)
{
    std::lock_guard<std::mutex> lk(m_mutex);
    m_log_sink = std::move(fn);
}

std::chrono::steady_clock::time_point KaitenUsbSession::last_message() const
{
    std::lock_guard<std::mutex> lk(m_mutex);
    return m_last_message;
}

void KaitenUsbSession::log(const std::string& line)
{
    BOOST_LOG_TRIVIAL(info) << "KaitenUsb: " << line;
    LogFn sink;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        sink = m_log_sink;
    }
    if (sink)
        sink(line);
}

bool KaitenUsbSession::start(std::string& error, KaitenUsbTransport::OpenError& kind)
{
    kind = KaitenUsbTransport::OpenError::None;
    if (!m_transport) {
        kind  = KaitenUsbTransport::OpenError::Other;
        error = "no USB transport on this platform";
        return false;
    }
    if (m_alive)
        return true;
    // After a broken channel the reader has ended on its own, or still runs
    // (failed write): collect it and close the channel before opening it
    // again. A joinable std::thread must never be replaced.
    if (m_reader.joinable()) {
        m_stop = true;
        m_reader.join();
        std::lock_guard<std::mutex> wl(m_write_mutex);
        m_transport->close();
    }
    if (!m_transport->open(error, kind)) {
        log("open failed: " + error);
        return false;
    }
    m_framer.reset();
    m_stop  = false;
    m_alive = true;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_last_message = std::chrono::steady_clock::now();
        m_broken_reason.clear();
    }
    m_reader = std::thread([this] { reader_loop(); });
    log("session started");
    return true;
}

void KaitenUsbSession::stop()
{
    m_stop = true;
    if (m_reader.joinable())
        m_reader.join();
    if (m_transport) {
        // A call() on another thread may be writing right now; closing under
        // the write lock keeps it from writing to a reused descriptor.
        std::lock_guard<std::mutex> wl(m_write_mutex);
        m_transport->close();
    }
    if (m_alive) {
        m_alive = false;
        log("session stopped");
    }
    fail_all("session stopped");
}

void KaitenUsbSession::fail_all(const std::string& why)
{
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        if (m_broken_reason.empty())
            m_broken_reason = why;
    }
    m_cv.notify_all();
}

void KaitenUsbSession::reader_loop()
{
    std::string              chunk;
    std::vector<std::string> messages;
    while (!m_stop) {
        chunk.clear();
        std::string err;
        if (!m_transport->read(chunk, 200, err)) {
            log("read failed: " + err);
            m_alive = false;
            fail_all(err);
            return;
        }
        if (chunk.empty())
            continue;
        messages.clear();
        if (!m_framer.feed(chunk.data(), chunk.size(), messages))
            log("oversized message dropped");
        for (const std::string& m : messages)
            dispatch(m);
    }
}

void KaitenUsbSession::dispatch(const std::string& text)
{
    const nlohmann::json j = nlohmann::json::parse(text, nullptr, false);
    if (j.is_discarded() || !j.is_object()) {
        log("unreadable message (" + std::to_string(text.size()) + " bytes)");
        return;
    }
    ++m_messages;
    NotificationFn notify;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        m_last_message = std::chrono::steady_clock::now();
        const bool is_response = j.contains("result") || j.contains("error");
        auto id_it = j.find("id");
        if (is_response && id_it != j.end() && id_it->is_number_integer()) {
            auto p = m_pending.find(id_it->get<long long>());
            if (p != m_pending.end()) {
                p->second.done     = true;
                p->second.response = j;
                m_cv.notify_all();
            }
            // else: a late or foreign answer -- ignored
            return;
        }
        if (is_response && (id_it == j.end() || id_it->is_null()) && !m_pending.empty()) {
            // kaiten answers a request it could not parse with id null
            // (jsonrpc.py _parse_error); give it to the oldest waiting call.
            auto p = m_pending.begin();
            p->second.done     = true;
            p->second.response = j;
            m_cv.notify_all();
            return;
        }
        if (!j.contains("method") || !j["method"].is_string())
            return;
        notify = m_notify;
    }
    if (notify)
        notify(j["method"].get<std::string>(), j.contains("params") ? j["params"] : nlohmann::json());
}

bool KaitenUsbSession::call(const std::string& method, const nlohmann::json& params,
                            nlohmann::json& response, std::string& error, int timeout_ms)
{
    response = nlohmann::json();
    std::string why;
    if (!kaiten_usb_method_allowed(method, params, why)) {
        error = why;
        log("refused " + method);
        return false;
    }
    if (!m_alive) {
        std::lock_guard<std::mutex> lk(m_mutex);
        error = m_broken_reason.empty() ? std::string("USB session not open") : m_broken_reason;
        return false;
    }
    long long id = 0;
    {
        std::lock_guard<std::mutex> lk(m_mutex);
        id = m_next_id++;
        m_pending[id] = Pending();
    }
    std::string request = kaiten_usb_build_request(id, method, params);
    if (request.size() > 4096) { // kaiten keeps at most 8192 bytes of an unfinished message
        kaiten_wipe(request);
        std::lock_guard<std::mutex> lk(m_mutex);
        m_pending.erase(id);
        error = "request too large";
        return false;
    }
    log("-> " + method + " #" + std::to_string(id)); // never the parameters
    const size_t size    = request.size();
    bool         written = false;
    {
        std::lock_guard<std::mutex> wl(m_write_mutex);
        written = m_transport->write(request, KAITEN_USB_WRITE_TIMEOUT_MS, error);
    }
    kaiten_wipe(request);
    if (!written) {
        log("write failed #" + std::to_string(id) + ": " + error);
        {
            std::lock_guard<std::mutex> lk(m_mutex);
            m_pending.erase(id);
        }
        // One USB packet is accepted whole or not at all: after a failed
        // write of at most one packet the channel is clean and the caller
        // may try again (a printer that is still starting does not read
        // yet). Of a longer request a part may be on the wire: then the
        // channel is unusable (KaitenUsbTransport::write) and later calls
        // fail at once.
        if (size > m_transport->max_packet_out()) {
            m_alive = false;
            fail_all("USB write failed: " + error);
        }
        return false;
    }
    std::unique_lock<std::mutex> lk(m_mutex);
    const bool got = m_cv.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] {
        auto p = m_pending.find(id);
        return (p != m_pending.end() && p->second.done) || !m_alive;
    });
    auto p = m_pending.find(id);
    if (got && p != m_pending.end() && p->second.done) {
        response = std::move(p->second.response);
        m_pending.erase(p);
        lk.unlock();
        const int code = kaiten_response_error_code(response);
        log("<- #" + std::to_string(id) + (code == 0 ? std::string(" ok") : " error " + std::to_string(code)));
        return true;
    }
    if (p != m_pending.end())
        m_pending.erase(p);
    if (!m_alive)
        error = m_broken_reason.empty() ? std::string("USB session closed") : m_broken_reason;
    else
        error = "timeout";
    lk.unlock();
    log("no answer #" + std::to_string(id) + ": " + error);
    return false;
}

KaitenScanResult kaiten_find_network(KaitenUsbSession& session, const std::string& name, std::string& path,
                                     std::string& error, int timeout_ms)
{
    nlohmann::json resp;
    if (!session.call("wifi_scan", nlohmann::json::array({ true }), resp, error, timeout_ms))
        return KaitenScanResult::Failed;
    if (kaiten_response_error_code(resp) != 0 || !resp.contains("result"))
        return KaitenScanResult::NotFound;
    const auto nets = kaiten_parse_wifi_scan(resp["result"]);
    for (const auto& n : nets)
        if (n.path == path)
            return KaitenScanResult::Found;
    for (const auto& n : nets)
        if (n.name == name) {
            path = n.path;
            return KaitenScanResult::Found;
        }
    return KaitenScanResult::NotFound;
}

// -- Network check ----------------------------------------------------------------

bool kaiten_tcp_handshake(const std::string& host, int timeout_ms, nlohmann::json& result, std::string& error, int port)
{
    namespace asio = boost::asio;
    using tcp      = asio::ip::tcp;
    const auto deadline  = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    auto       remaining = [&] {
        const auto d = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        return d.count() > 0 ? d : std::chrono::milliseconds(0);
    };
    result = nlohmann::json();
    try {
        asio::io_context          io;
        tcp::socket               sock(io);
        tcp::resolver             resolver(io);
        boost::system::error_code ec;
        const auto endpoints = resolver.resolve(host, std::to_string(port), ec);
        if (ec) {
            error = ec.message();
            return false;
        }
        bool                      connected = false;
        boost::system::error_code cec;
        asio::async_connect(sock, endpoints, [&](const boost::system::error_code& e, const tcp::endpoint&) {
            cec       = e;
            connected = true;
        });
        io.run_for(remaining());
        if (!connected) {
            error = "timeout";
            return false;
        }
        if (cec) {
            error = cec.message();
            return false;
        }
        const std::string req = kaiten_usb_build_request(1, "handshake", nlohmann::json::object());
        asio::write(sock, asio::buffer(req), ec);
        if (ec) {
            error = ec.message();
            return false;
        }
        KaitenJsonFramer         framer;
        std::vector<std::string> messages;
        char                     buf[4096];
        while (remaining().count() > 0) {
            bool                      got = false;
            size_t                    n   = 0;
            boost::system::error_code rec;
            io.restart();
            sock.async_read_some(asio::buffer(buf), [&](const boost::system::error_code& e, size_t k) {
                rec = e;
                n   = k;
                got = true;
            });
            io.run_for(remaining());
            if (!got)
                break;
            if (rec) {
                error = rec.message();
                return false;
            }
            messages.clear();
            framer.feed(buf, n, messages);
            for (const std::string& m : messages) {
                const nlohmann::json j = nlohmann::json::parse(m, nullptr, false);
                if (!j.is_object() || !j.contains("id") || !j["id"].is_number_integer() || j["id"].get<long long>() != 1)
                    continue;
                if (j.contains("result") && j["result"].is_object()) {
                    result = j["result"];
                    return true;
                }
                error = kaiten_response_error_message(j);
                return false;
            }
        }
        error = "timeout";
        return false;
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

} // namespace Slic3r
