// MakerBot / UltiMaker Fork - Wi-Fi setup over USB: Windows transport.
// Not tested with a printer yet; the dialog says so.
//
// The printer's gadget (g_3dprinter, firmware 2.6.3) carries Microsoft OS
// 1.0 descriptors that ask for WinUSB (string 0xEE "MSFT100", compatible
// id "WINUSB"), so Windows 8 and later bind WinUSB without a driver
// package. Where the USB printer class driver (usbprint) holds the device
// instead, its device interface is used with ReadFile/WriteFile.
// winusb.dll is loaded at run time: nothing new is linked; SetupAPI is
// linked already.

#ifdef _WIN32

#if !defined(_WIN32_WINNT)
#  define _WIN32_WINNT 0x0601 // CancelIoEx
#endif
#if !defined(NOMINMAX)
#  define NOMINMAX
#endif

#include "KaitenUsbPlatform.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include <windows.h>
#include <setupapi.h>
#include <winusb.h>

namespace Slic3r {
namespace kaiten_usb_native {
namespace {

// GUID_DEVINTERFACE_USB_DEVICE and GUID_DEVINTERFACE_USBPRINT
const GUID kGuidUsbDevice = { 0xA5DCBF10, 0x6530, 0x11D2, { 0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED } };
const GUID kGuidUsbPrint   = { 0x28D78FAD, 0x5A12, 0x11D1, { 0xAE, 0x5B, 0x00, 0x00, 0xF8, 0x03, 0xA8, 0xC2 } };

constexpr DWORD READ_SIZE = 16384; // a multiple of 512

std::string narrow(const wchar_t* w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1)
        return {};
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    s.resize(size_t(n - 1));
    return s;
}

std::wstring widen(const std::string& s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 1)
        return {};
    std::wstring w(size_t(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    w.resize(size_t(n - 1));
    return w;
}

std::string lower(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

std::string win_error(const char* what, DWORD e)
{
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%s: Windows error %lu", what, static_cast<unsigned long>(e));
    return buf;
}

bool is_gone(DWORD e)
{
    return e == ERROR_DEVICE_NOT_CONNECTED || e == ERROR_GEN_FAILURE || e == ERROR_BAD_COMMAND ||
           e == ERROR_FILE_NOT_FOUND || e == ERROR_DEV_NOT_EXIST;
}

std::string service_of(HDEVINFO set, SP_DEVINFO_DATA& info)
{
    wchar_t buf[256] = {};
    DWORD   type = 0, need = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_SERVICE, &type, reinterpret_cast<PBYTE>(buf),
                                           sizeof(buf) - sizeof(wchar_t), &need))
        return {};
    return lower(narrow(buf));
}

// The hub registers the generic USB device interface for every device: with
// WinUSB as function driver it is opened directly. Devices held by usbprint
// come through the printer interface instead; other drivers are listed as
// not accessible so that the dialog can name the driver. A device shows up once.
void collect(const GUID& guid, bool usb_device_pass, std::vector<KaitenUsbDeviceInfo>& out)
{
    HDEVINFO set = SetupDiGetClassDevsW(&guid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE)
        return;
    for (DWORD i = 0;; ++i) {
        SP_DEVICE_INTERFACE_DATA ifd {};
        ifd.cbSize = sizeof(ifd);
        if (!SetupDiEnumDeviceInterfaces(set, nullptr, &guid, i, &ifd))
            break;
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, nullptr, 0, &need, nullptr);
        if (need < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W))
            continue;
        std::vector<BYTE> buf(need + sizeof(wchar_t), 0);
        auto* detail   = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        SP_DEVINFO_DATA info {};
        info.cbSize = sizeof(info);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, detail, need, nullptr, &info))
            continue;
        const std::string path = narrow(detail->DevicePath);
        uint16_t          pid  = 0;
        std::string       tail;
        if (!parse_windows_path(path, pid, tail) || !kaiten_usb_is_kaiten_pid(pid))
            continue;
        std::string service = service_of(set, info);
        if (usb_device_pass && service == "usbprint")
            continue; // listed by the printer interface pass
        if (!usb_device_pass)
            service = "usbprint";
        KaitenUsbDeviceInfo d;
        d.node        = path;
        d.vid         = KAITEN_USB_VID;
        d.pid         = pid;
        d.serial_tail = tail;
        d.model       = kaiten_usb_model_name(pid);
        if (d.model.empty()) {
            char m[32];
            std::snprintf(m, sizeof(m), "USB 23C1:%04X", unsigned(pid));
            d.model = m;
        }
        char loc[32];
        std::snprintf(loc, sizeof(loc), "usb:%04x:%s", unsigned(pid), tail.c_str());
        d.locator          = loc;
        d.interface_number = 0;
        d.interface_class  = 7;
        d.resolve_at_open  = true;
        d.kernel_driver    = service.empty() ? std::string("none") : service;
        // No per-user device permissions on Windows: only the driver decides.
        d.accessible = service == "winusb" || service == "usbprint";
        out.push_back(std::move(d));
    }
    SetupDiDestroyDeviceInfoList(set);
}

// -- WinUSB -----------------------------------------------------------------------

template <class F> bool load_proc(HMODULE dll, const char* name, F& fn)
{
    fn = reinterpret_cast<F>(reinterpret_cast<void (*)()>(GetProcAddress(dll, name)));
    return fn != nullptr;
}

struct WinUsbApi
{
    HMODULE                                   dll { nullptr };
    decltype(&::WinUsb_Initialize)            Initialize { nullptr };
    decltype(&::WinUsb_Free)                  Free { nullptr };
    decltype(&::WinUsb_QueryInterfaceSettings) QueryInterfaceSettings { nullptr };
    decltype(&::WinUsb_QueryPipe)             QueryPipe { nullptr };
    decltype(&::WinUsb_ResetPipe)             ResetPipe { nullptr };
    decltype(&::WinUsb_ReadPipe)              ReadPipe { nullptr };
    decltype(&::WinUsb_WritePipe)             WritePipe { nullptr };
    decltype(&::WinUsb_AbortPipe)             AbortPipe { nullptr };
    decltype(&::WinUsb_GetOverlappedResult)   GetOverlappedResult { nullptr };

    bool load(std::string& error)
    {
        if (dll)
            return true;
        dll = LoadLibraryW(L"winusb.dll");
        if (!dll) {
            error = win_error("LoadLibrary winusb.dll", GetLastError());
            return false;
        }
        const bool ok = load_proc(dll, "WinUsb_Initialize", Initialize) && load_proc(dll, "WinUsb_Free", Free) &&
                        load_proc(dll, "WinUsb_QueryInterfaceSettings", QueryInterfaceSettings) &&
                        load_proc(dll, "WinUsb_QueryPipe", QueryPipe) &&
                        load_proc(dll, "WinUsb_ResetPipe", ResetPipe) &&
                        load_proc(dll, "WinUsb_ReadPipe", ReadPipe) && load_proc(dll, "WinUsb_WritePipe", WritePipe) &&
                        load_proc(dll, "WinUsb_AbortPipe", AbortPipe) &&
                        load_proc(dll, "WinUsb_GetOverlappedResult", GetOverlappedResult);
        if (!ok) {
            error = "winusb.dll lacks an expected function";
            FreeLibrary(dll);
            dll = nullptr;
        }
        return ok;
    }
    ~WinUsbApi()
    {
        if (dll)
            FreeLibrary(dll);
    }
};

KaitenUsbTransport::OpenError open_kind(DWORD e)
{
    if (e == ERROR_ACCESS_DENIED || e == ERROR_SHARING_VIOLATION || e == ERROR_BUSY)
        return KaitenUsbTransport::OpenError::Busy;
    if (is_gone(e))
        return KaitenUsbTransport::OpenError::Gone;
    return KaitenUsbTransport::OpenError::Other;
}

// Shared by both transports: one overlapped read always queued, a bounded write.
class OverlappedTransport : public KaitenUsbTransport
{
public:
    explicit OverlappedTransport(KaitenUsbDeviceInfo dev) : m_dev(std::move(dev)), m_buf(READ_SIZE) {}

protected:
    bool open_file(std::string& error, OpenError& kind)
    {
        const std::wstring path = widen(m_dev.node);
        m_file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        if (m_file == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            kind  = open_kind(e);
            error = win_error("open printer", e);
            return false;
        }
        m_rov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        m_wov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!m_rov.hEvent || !m_wov.hEvent) {
            kind  = OpenError::Other;
            error = win_error("CreateEvent", GetLastError());
            return false;
        }
        return true;
    }

    void close_handles()
    {
        if (m_rov.hEvent) CloseHandle(m_rov.hEvent);
        if (m_wov.hEvent) CloseHandle(m_wov.hEvent);
        m_rov.hEvent = m_wov.hEvent = nullptr;
        if (m_file != INVALID_HANDLE_VALUE)
            CloseHandle(m_file);
        m_file    = INVALID_HANDLE_VALUE;
        m_pending = false;
    }

    // Starts a read, or false with `error` set.
    virtual bool start_read(std::string& error)          = 0;
    virtual bool read_result(DWORD& n, bool wait)        = 0;
    virtual bool start_write(const std::string& data)    = 0;
    virtual bool write_result(DWORD& n, bool wait)       = 0;
    virtual void abort_write()                           = 0;
    virtual bool clear_stall_in() { return false; }

public:
    bool read(std::string& out, int timeout_ms, std::string& error) override
    {
        if (m_file == INVALID_HANDLE_VALUE) {
            error = "not open";
            return false;
        }
        if (!m_pending && !start_read(error))
            return false;
        const DWORD w = WaitForSingleObject(m_rov.hEvent, timeout_ms > 0 ? DWORD(timeout_ms) : 0);
        if (w == WAIT_TIMEOUT)
            return true; // the read stays queued: nothing is lost
        if (w != WAIT_OBJECT_0) {
            error = win_error("wait", GetLastError());
            return false;
        }
        DWORD n = 0;
        m_pending = false;
        if (!read_result(n, false)) {
            const DWORD e = GetLastError();
            if (e == ERROR_OPERATION_ABORTED || e == ERROR_SEM_TIMEOUT)
                return start_read(error);
            // WinUSB reports a stalled pipe as ERROR_GEN_FAILURE: clear it once,
            // as the Linux transport does with USBDEVFS_CLEAR_HALT.
            if (e == ERROR_GEN_FAILURE && !m_stall_cleared && clear_stall_in()) {
                m_stall_cleared = true;
                return start_read(error);
            }
            error = is_gone(e) ? std::string("USB device disconnected") : win_error("USB read", e);
            return false;
        }
        m_stall_cleared = false;
        out.append(m_buf.data(), size_t(n));
        return start_read(error);
    }

    bool write(const std::string& data, int timeout_ms, std::string& error) override
    {
        if (m_file == INVALID_HANDLE_VALUE) {
            error = "not open";
            return false;
        }
        ResetEvent(m_wov.hEvent);
        if (!start_write(data) && GetLastError() != ERROR_IO_PENDING) {
            const DWORD e = GetLastError();
            error = is_gone(e) ? std::string("USB device disconnected") : win_error("USB write", e);
            return false;
        }
        DWORD n = 0;
        if (WaitForSingleObject(m_wov.hEvent, timeout_ms > 0 ? DWORD(timeout_ms) : 0) != WAIT_OBJECT_0) {
            abort_write();
            write_result(n, true);
            error = "USB write timeout";
            return false;
        }
        if (!write_result(n, false) || n != data.size()) {
            error = win_error("USB write", GetLastError());
            return false;
        }
        return true;
    }

protected:
    KaitenUsbDeviceInfo m_dev;
    HANDLE              m_file { INVALID_HANDLE_VALUE };
    OVERLAPPED          m_rov {};
    OVERLAPPED          m_wov {};
    std::vector<char>   m_buf;
    bool                m_pending { false };
    bool                m_stall_cleared { false };
};

class WinUsbTransport : public OverlappedTransport
{
public:
    using OverlappedTransport::OverlappedTransport;
    ~WinUsbTransport() override { close(); }

    bool open(std::string& error, OpenError& kind) override
    {
        kind = OpenError::None;
        if (!m_api.load(error)) {
            kind = OpenError::Other;
            return false;
        }
        if (!open_file(error, kind)) {
            close();
            return false;
        }
        if (!m_api.Initialize(m_file, &m_wh)) {
            const DWORD e = GetLastError();
            kind  = open_kind(e);
            error = win_error("WinUsb_Initialize", e);
            close();
            return false;
        }
        USB_INTERFACE_DESCRIPTOR ifd {};
        if (m_api.QueryInterfaceSettings(m_wh, 0, &ifd)) {
            for (UCHAR i = 0; i < ifd.bNumEndpoints; ++i) {
                WINUSB_PIPE_INFORMATION pi {};
                if (!m_api.QueryPipe(m_wh, 0, i, &pi) || pi.PipeType != UsbdPipeTypeBulk)
                    continue;
                if (pi.PipeId & 0x80) {
                    if (!m_in) m_in = pi.PipeId;
                } else if (!m_out) {
                    m_out = pi.PipeId;
                }
            }
        }
        if (!m_in || !m_out) {
            kind  = OpenError::Other;
            error = "no bulk endpoints on the printer interface";
            close();
            return false;
        }
        // No SHORT_PACKET_TERMINATE: requests never fill whole packets
        // (KaitenUsbSession pads them), and a zero-length packet reads as end of
        // file on the printer.
        if (!start_read(error)) {
            kind = OpenError::Other;
            close();
            return false;
        }
        return true;
    }

    void close() override
    {
        if (m_wh) {
            if (m_pending) {
                m_api.AbortPipe(m_wh, m_in);
                DWORD n = 0;
                m_api.GetOverlappedResult(m_wh, &m_rov, &n, TRUE);
            }
            m_api.Free(m_wh);
            m_wh = nullptr;
        }
        close_handles();
    }

protected:
    bool start_read(std::string& error) override
    {
        ResetEvent(m_rov.hEvent);
        if (m_api.ReadPipe(m_wh, m_in, reinterpret_cast<PUCHAR>(m_buf.data()), ULONG(m_buf.size()), nullptr, &m_rov) ||
            GetLastError() == ERROR_IO_PENDING) {
            m_pending = true;
            return true;
        }
        const DWORD e = GetLastError();
        error = is_gone(e) ? std::string("USB device disconnected") : win_error("WinUsb_ReadPipe", e);
        return false;
    }
    bool read_result(DWORD& n, bool wait) override { return m_api.GetOverlappedResult(m_wh, &m_rov, &n, wait) != FALSE; }
    bool start_write(const std::string& data) override
    {
        return m_api.WritePipe(m_wh, m_out, reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())), ULONG(data.size()),
                               nullptr, &m_wov) != FALSE;
    }
    bool write_result(DWORD& n, bool wait) override { return m_api.GetOverlappedResult(m_wh, &m_wov, &n, wait) != FALSE; }
    void abort_write() override { m_api.AbortPipe(m_wh, m_out); }
    bool clear_stall_in() override { return m_api.ResetPipe(m_wh, m_in) != FALSE; }

private:
    WinUsbApi               m_api;
    WINUSB_INTERFACE_HANDLE m_wh { nullptr };
    UCHAR                   m_in { 0 };
    UCHAR                   m_out { 0 };
};

class UsbPrintTransport : public OverlappedTransport
{
public:
    using OverlappedTransport::OverlappedTransport;
    ~UsbPrintTransport() override { close(); }

    bool open(std::string& error, OpenError& kind) override
    {
        kind = OpenError::None;
        if (!open_file(error, kind) || !start_read(error)) {
            if (kind == OpenError::None)
                kind = OpenError::Other;
            close();
            return false;
        }
        return true;
    }

    void close() override
    {
        if (m_file != INVALID_HANDLE_VALUE && m_pending) {
            CancelIoEx(m_file, &m_rov);
            DWORD n = 0;
            GetOverlappedResult(m_file, &m_rov, &n, TRUE);
        }
        close_handles();
    }

protected:
    bool start_read(std::string& error) override
    {
        ResetEvent(m_rov.hEvent);
        if (ReadFile(m_file, m_buf.data(), DWORD(m_buf.size()), nullptr, &m_rov) || GetLastError() == ERROR_IO_PENDING) {
            m_pending = true;
            return true;
        }
        const DWORD e = GetLastError();
        error = is_gone(e) ? std::string("USB device disconnected") : win_error("ReadFile", e);
        return false;
    }
    bool read_result(DWORD& n, bool wait) override { return GetOverlappedResult(m_file, &m_rov, &n, wait) != FALSE; }
    bool start_write(const std::string& data) override
    {
        return WriteFile(m_file, data.data(), DWORD(data.size()), nullptr, &m_wov) != FALSE;
    }
    bool write_result(DWORD& n, bool wait) override { return GetOverlappedResult(m_file, &m_wov, &n, wait) != FALSE; }
    void abort_write() override { CancelIoEx(m_file, &m_wov); }
};

} // namespace

std::vector<KaitenUsbDeviceInfo> enumerate()
{
    std::vector<KaitenUsbDeviceInfo> out;
    collect(kGuidUsbDevice, true, out);
    collect(kGuidUsbPrint, false, out);
    std::sort(out.begin(), out.end(),
              [](const KaitenUsbDeviceInfo& a, const KaitenUsbDeviceInfo& b) { return a.node < b.node; });
    return out;
}

std::unique_ptr<KaitenUsbTransport> make_transport(const KaitenUsbDeviceInfo& dev)
{
    if (dev.kernel_driver == "winusb")
        return std::make_unique<WinUsbTransport>(dev);
    if (dev.kernel_driver == "usbprint")
        return std::make_unique<UsbPrintTransport>(dev);
    return nullptr;
}

} // namespace kaiten_usb_native
} // namespace Slic3r

#endif // _WIN32
