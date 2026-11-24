// MakerBot / UltiMaker Fork - Wi-Fi setup over USB: macOS transport.
// Not tested with a printer yet; the dialog says so.
//
// IOKit's USB user client, as MakerBot's own USB service did through
// libusb: the printer interface (class 07) has no kernel driver on macOS,
// so a normal user may open it. IOKit and CoreFoundation are linked
// already (src/CMakeLists.txt, tests/CMakeLists.txt): no new dependency.
// One asynchronous bulk read is always queued; its completion arrives on a
// private run loop thread. Writes are synchronous with a timeout.

#ifdef __APPLE__

#include "KaitenUsbPlatform.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/usb/IOUSBLib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

namespace Slic3r {
namespace kaiten_usb_native {
namespace {

using UsbInterface = IOUSBInterfaceInterface300;

constexpr UInt32 READ_SIZE = 16384; // a multiple of 512

std::string io_error(const char* what, IOReturn r)
{
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%s: IOKit error 0x%08x", what, static_cast<unsigned>(r));
    return buf;
}

bool is_gone(IOReturn r)
{
    return r == kIOReturnNoDevice || r == kIOReturnNotResponding || r == kIOReturnNotAttached ||
           r == kIOReturnOffline;
}

CFTypeRef reg_property(io_registry_entry_t entry, const char* key)
{
    CFStringRef name = CFStringCreateWithCString(kCFAllocatorDefault, key, kCFStringEncodingUTF8);
    if (!name)
        return nullptr;
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, name, kCFAllocatorDefault, 0);
    CFRelease(name);
    return value;
}

bool reg_number(io_registry_entry_t entry, const char* key, long long& out)
{
    CFTypeRef value = reg_property(entry, key);
    if (!value)
        return false;
    bool ok = false;
    if (CFGetTypeID(value) == CFNumberGetTypeID())
        ok = CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberLongLongType, &out) != 0;
    CFRelease(value);
    return ok;
}

std::string reg_string(io_registry_entry_t entry, const char* key)
{
    CFTypeRef value = reg_property(entry, key);
    if (!value)
        return {};
    std::string out;
    char        buf[256];
    if (CFGetTypeID(value) == CFStringGetTypeID() &&
        CFStringGetCString(static_cast<CFStringRef>(value), buf, sizeof(buf), kCFStringEncodingUTF8))
        out = buf;
    CFRelease(value);
    return out;
}

bool is_interface(io_registry_entry_t entry)
{
    return IOObjectConformsTo(entry, "IOUSBHostInterface") || IOObjectConformsTo(entry, "IOUSBInterface");
}

void add_device(io_service_t device, std::vector<KaitenUsbDeviceInfo>& out)
{
    long long vid = 0, pid = 0;
    if (!reg_number(device, "idVendor", vid) || vid != KAITEN_USB_VID)
        return;
    if (!reg_number(device, "idProduct", pid) || !kaiten_usb_is_kaiten_pid(uint16_t(pid)))
        return;
    KaitenUsbDeviceInfo d;
    d.vid   = KAITEN_USB_VID;
    d.pid   = uint16_t(pid);
    d.model = kaiten_usb_model_name(d.pid);
    if (d.model.empty()) {
        char m[32];
        std::snprintf(m, sizeof(m), "USB 23C1:%04X", unsigned(d.pid));
        d.model = m;
    }
    std::string serial = reg_string(device, "USB Serial Number");
    if (serial.empty())
        serial = reg_string(device, "kUSBSerialNumberString");
    if (serial.size() >= 4)
        d.serial_tail = serial.substr(serial.size() - 4);
    long long location = 0;
    reg_number(device, "locationID", location);
    char loc[32];
    std::snprintf(loc, sizeof(loc), "mac:%08llx", static_cast<unsigned long long>(location));
    d.locator = loc;

    // The interfaces sit below the device in the service plane once macOS has
    // set the configuration. Prefer the printer class (07), as on Linux.
    io_iterator_t it = IO_OBJECT_NULL;
    if (IORegistryEntryCreateIterator(device, kIOServicePlane, kIORegistryIterateRecursively, &it) == KERN_SUCCESS) {
        io_registry_entry_t child;
        while ((child = IOIteratorNext(it)) != IO_OBJECT_NULL) {
            long long cls = -1, number = -1;
            uint64_t  id  = 0;
            if (is_interface(child) && reg_number(child, "bInterfaceClass", cls) &&
                reg_number(child, "bInterfaceNumber", number) &&
                IORegistryEntryGetRegistryEntryID(child, &id) == KERN_SUCCESS &&
                (d.interface_number < 0 || (cls == 7 && d.interface_class != 7))) {
                char node[48];
                std::snprintf(node, sizeof(node), "ioreg:%llx", static_cast<unsigned long long>(id));
                d.node             = node;
                d.interface_number = int(number);
                d.interface_class  = int(cls);
            }
            IOObjectRelease(child);
        }
        IOObjectRelease(it);
    }
    d.resolve_at_open = true;
    d.accessible      = true; // decided by USBInterfaceOpen
    out.push_back(std::move(d));
}

class MacUsbTransport : public KaitenUsbTransport
{
public:
    explicit MacUsbTransport(KaitenUsbDeviceInfo dev) : m_dev(std::move(dev)), m_buf(READ_SIZE) {}
    ~MacUsbTransport() override { close(); }

    bool open(std::string& error, OpenError& kind) override
    {
        kind = OpenError::Other;
        if (m_intf) {
            error = "already open";
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_data.clear();
            m_error.clear();
            m_failed = m_pending = m_closing = m_stall_cleared = false;
        }
        m_stop_loop = false;
        if (m_dev.node.rfind("ioreg:", 0) != 0) {
            error = "no printer interface";
            return false;
        }
        const uint64_t id      = std::strtoull(m_dev.node.c_str() + 6, nullptr, 16);
        io_service_t   service = IOServiceGetMatchingService(MACH_PORT_NULL, IORegistryEntryIDMatching(id));
        if (service == IO_OBJECT_NULL) {
            kind  = OpenError::Gone;
            error = "USB device disconnected";
            return false;
        }
        IOCFPlugInInterface** plugin = nullptr;
        SInt32                score  = 0;
        IOReturn r = IOCreatePlugInInterfaceForService(service, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID,
                                                       &plugin, &score);
        IOObjectRelease(service);
        if (r != kIOReturnSuccess || !plugin) {
            error = io_error("IOCreatePlugInInterfaceForService", r);
            return false;
        }
        const HRESULT hr = (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300),
                                                     reinterpret_cast<LPVOID*>(&m_intf));
        (*plugin)->Release(plugin);
        if (hr != S_OK || !m_intf) {
            m_intf = nullptr;
            error  = "IOKit USB interface not available";
            return false;
        }
        r = (*m_intf)->USBInterfaceOpen(m_intf);
        if (r != kIOReturnSuccess) {
            if (r == kIOReturnExclusiveAccess)
                kind = OpenError::Busy;
            else if (r == kIOReturnNotPermitted || r == kIOReturnNotPrivileged)
                kind = OpenError::Permission;
            else if (is_gone(r))
                kind = OpenError::Gone;
            error = io_error("USBInterfaceOpen", r);
            (*m_intf)->Release(m_intf);
            m_intf = nullptr;
            return false;
        }
        m_open = true;
        UInt8 endpoints = 0;
        (*m_intf)->GetNumEndpoints(m_intf, &endpoints);
        for (int ref = 1; ref <= int(endpoints); ++ref) {
            UInt8  direction = 0, number = 0, type = 0, interval = 0;
            UInt16 max_packet = 0;
            if ((*m_intf)->GetPipeProperties(m_intf, UInt8(ref), &direction, &number, &type, &max_packet,
                                             &interval) != kIOReturnSuccess ||
                type != kUSBBulk)
                continue;
            if (direction == kUSBIn && m_in == 0)
                m_in = UInt8(ref);
            else if (direction == kUSBOut && m_out == 0)
                m_out = UInt8(ref);
        }
        if (m_in == 0 || m_out == 0) {
            error = "no bulk endpoints on the printer interface";
            close();
            return false;
        }
        r = (*m_intf)->CreateInterfaceAsyncEventSource(m_intf, &m_source);
        if (r != kIOReturnSuccess || !m_source) {
            m_source = nullptr;
            error    = io_error("CreateInterfaceAsyncEventSource", r);
            close();
            return false;
        }
        // The completions of ReadPipeAsync arrive on the run loop that holds the
        // event source. Short turns instead of CFRunLoopStop(), which is lost
        // when it comes before the loop runs.
        m_thread = std::thread([this] {
            CFRunLoopRef loop = CFRunLoopGetCurrent();
            CFRunLoopAddSource(loop, m_source, kCFRunLoopDefaultMode);
            while (!m_stop_loop)
                CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, false);
            CFRunLoopRemoveSource(loop, m_source, kCFRunLoopDefaultMode);
        });
        bool queued = false;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            queued = queue_read_locked();
            if (!queued)
                error = m_error;
        }
        if (!queued) {
            close();
            return false;
        }
        kind = OpenError::None;
        return true;
    }

    bool write(const std::string& data, int timeout_ms, std::string& error) override
    {
        if (!m_open) {
            error = "not open";
            return false;
        }
        std::vector<char> copy(data.begin(), data.end()); // WritePipeTO takes a non-const buffer
        const UInt32      timeout = UInt32(timeout_ms > 0 ? timeout_ms : 1);
        const IOReturn    r = (*m_intf)->WritePipeTO(m_intf, m_out, copy.data(), UInt32(copy.size()), timeout, timeout);
        if (r == kIOReturnSuccess)
            return true;
        if (r == kIOUSBTransactionTimeout || r == kIOUSBPipeStalled) {
            // Puts the data toggle of both ends back in step for the next request.
            (*m_intf)->ClearPipeStallBothEnds(m_intf, m_out);
            error = r == kIOUSBTransactionTimeout ? std::string("USB write timeout") : io_error("USB write", r);
            return false;
        }
        error = is_gone(r) ? std::string("USB device disconnected") : io_error("USB write", r);
        return false;
    }

    bool read(std::string& out, int timeout_ms, std::string& error) override
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (!m_open) {
            error = "not open";
            return false;
        }
        m_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0),
                      [this] { return !m_data.empty() || m_failed; });
        if (!m_data.empty()) {
            out.append(m_data);
            m_data.clear();
            return true;
        }
        if (m_failed) {
            error = m_error;
            return false;
        }
        return true;
    }

    void close() override
    {
        if (!m_intf)
            return;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_closing = true;
        }
        if (m_in != 0 && m_open)
            (*m_intf)->AbortPipe(m_intf, m_in);
        if (m_thread.joinable()) {
            {
                // The aborted read completes on the run loop thread.
                std::unique_lock<std::mutex> lock(m_mutex);
                m_cv.wait_for(lock, std::chrono::seconds(2), [this] { return !m_pending; });
            }
            m_stop_loop = true;
            m_thread.join();
        }
        if (m_source) {
            CFRelease(m_source);
            m_source = nullptr;
        }
        if (m_open)
            (*m_intf)->USBInterfaceClose(m_intf);
        (*m_intf)->Release(m_intf);
        m_intf = nullptr;
        std::lock_guard<std::mutex> lock(m_mutex);
        m_open    = false;
        m_pending = false;
        m_in = m_out = 0;
    }

private:
    // Called with m_mutex held.
    bool queue_read_locked()
    {
        const IOReturn r = (*m_intf)->ReadPipeAsync(m_intf, m_in, m_buf.data(), UInt32(m_buf.size()),
                                                    &MacUsbTransport::read_done, this);
        if (r != kIOReturnSuccess) {
            m_failed = true;
            m_error  = is_gone(r) ? std::string("USB device disconnected") : io_error("ReadPipeAsync", r);
            return false;
        }
        m_pending = true;
        return true;
    }

    // On the run loop thread.
    static void read_done(void* refcon, IOReturn result, void* arg0)
    {
        auto*                       self = static_cast<MacUsbTransport*>(refcon);
        const size_t                n    = size_t(reinterpret_cast<uintptr_t>(arg0));
        std::lock_guard<std::mutex> lock(self->m_mutex);
        self->m_pending = false;
        if (self->m_closing) {
            self->m_cv.notify_all();
            return;
        }
        if (result == kIOReturnSuccess) {
            self->m_data.append(self->m_buf.data(), std::min(n, self->m_buf.size()));
            self->m_stall_cleared = false;
            self->queue_read_locked();
        } else if (result == kIOUSBPipeStalled && !self->m_stall_cleared) {
            // As the Linux transport does with USBDEVFS_CLEAR_HALT, once.
            self->m_stall_cleared = true;
            (*self->m_intf)->ClearPipeStallBothEnds(self->m_intf, self->m_in);
            self->queue_read_locked();
        } else {
            self->m_failed = true;
            self->m_error  = is_gone(result) || result == kIOReturnAborted ? std::string("USB device disconnected")
                                                                           : io_error("USB read", result);
        }
        self->m_cv.notify_all();
    }

    KaitenUsbDeviceInfo     m_dev;
    UsbInterface**          m_intf { nullptr };
    bool                    m_open { false };
    UInt8                   m_in { 0 };
    UInt8                   m_out { 0 };
    std::vector<char>       m_buf;
    CFRunLoopSourceRef      m_source { nullptr };
    std::atomic<bool>       m_stop_loop { false };
    std::thread             m_thread;
    std::mutex              m_mutex;
    std::condition_variable m_cv;
    std::string             m_data;
    std::string             m_error;
    bool                    m_failed { false };
    bool                    m_pending { false };
    bool                    m_closing { false };
    bool                    m_stall_cleared { false };
};

} // namespace

std::vector<KaitenUsbDeviceInfo> enumerate()
{
    std::vector<KaitenUsbDeviceInfo> out;
    // IOUSBHostDevice since macOS 10.11; the older class name is only a fallback.
    for (const char* cls : { "IOUSBHostDevice", "IOUSBDevice" }) {
        io_iterator_t it = IO_OBJECT_NULL;
        if (IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching(cls), &it) != KERN_SUCCESS)
            continue;
        io_service_t device;
        while ((device = IOIteratorNext(it)) != IO_OBJECT_NULL) {
            add_device(device, out);
            IOObjectRelease(device);
        }
        IOObjectRelease(it);
        if (!out.empty())
            break;
    }
    std::sort(out.begin(), out.end(),
              [](const KaitenUsbDeviceInfo& a, const KaitenUsbDeviceInfo& b) { return a.locator < b.locator; });
    return out;
}

std::unique_ptr<KaitenUsbTransport> make_transport(const KaitenUsbDeviceInfo& dev)
{
    return std::make_unique<MacUsbTransport>(dev);
}

} // namespace kaiten_usb_native
} // namespace Slic3r

#endif // __APPLE__
