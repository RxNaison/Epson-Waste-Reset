#include "ewr/usb.h"
#include "transport/usb_driver.h"
#include "ewr/format.h"
#include "transport/usb_backend.h"
#include "transport/usb_backends_internal.h"
#include "transport/usb_timing.h"
#include "ewr/deviceid.h"
#include "ewr/log.h"
// Distro packages install the header under libusb-1.0/; Homebrew relies on
// the pkg-config include dir already pointing inside that folder.
#if __has_include(<libusb-1.0/libusb.h>)
#include <libusb-1.0/libusb.h>
#else
#include <libusb.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <memory>
#include <mutex>
#include <ostream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

// libusb USB backend: enumeration (printer-class first, vendor-specific
// fallback) and raw bulk I/O.
//
// The whole backend on Linux and macOS; on Windows it runs alongside
// usb_windows.cpp (see usb_composite.cpp) for the WinUSB-bound vendor
// interfaces. Anything another driver owns just fails to claim.
//
// The run choreography (pin, retry, fallback, banners) lives in
// usb_driver.cpp; see ewr/usb_backend.h for the seam.
//
// On Android an app may not enumerate USB devices itself: it asks the user,
// opens the printer through UsbManager and hands EWR the file descriptor.
// libusb wraps that one (libusb_wrap_sys_device) instead of enumerating, and
// everything after - candidates, claim, bulk transfers, GET_DEVICE_ID - is
// the same code as on Linux. The descriptor stays the app's: never closed
// here, and no kernel driver is detached (Android does not allow it; the
// app's claimInterface(force) already did).

namespace ewr {

#ifdef __ANDROID__
    namespace {

        std::mutex g_androidFdMutex;
        std::vector<int> g_androidFds;

    } // namespace

    void usb::SetAndroidFds(const std::vector<int>& fds)
    {
        std::lock_guard<std::mutex> lock(g_androidFdMutex);
        g_androidFds = fds;
    }
#endif

    namespace {

        using namespace usb::timing;

        struct LibusbCandidate
        {
            libusb_device* device = nullptr; // borrowed ref, owned by the device list
            uint16_t pid = 0;
            int interfaceNumber = -1;
            unsigned char epIn = 0;
            unsigned char epOut = 0;
            bool printerClass = false;
            // Android: the app opened the device; this is its wrapped handle.
            libusb_device_handle* preopened = nullptr;
        };

        struct OpenInterface
        {
            libusb_device_handle* handle = nullptr;
            int interfaceNumber = -1;
            bool detachedKernelDriver = false;
            bool borrowed = false; // the handle is the app's: release, never close
        };

        class LibusbTransport final : public ITransport
        {
        public:
            LibusbTransport(libusb_device_handle* handle, unsigned char epIn, unsigned char epOut, std::ostream& trace)
                : handle_(handle), epIn_(epIn), epOut_(epOut), trace_(trace) {}

            bool Send(const std::vector<unsigned char>& packet) override
            {
                const auto start = std::chrono::steady_clock::now();

                int transferred = 0;
                int status = libusb_bulk_transfer(handle_, epOut_,
                    const_cast<unsigned char*>(packet.data()),
                    static_cast<int>(packet.size()), &transferred, kWriteTimeoutMs);

                const long long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start).count();

                if (status == 0)
                {
                    trace_ << "[io] OUT " << transferred << "/" << packet.size() << " bytes in "
                           << elapsedMs << " ms.\n";
                }
                else
                {
                    trace_ << "[!] Bulk OUT failed after " << elapsedMs << " ms: "
                           << libusb_error_name(status) << " (" << transferred << "/"
                           << packet.size() << " bytes transferred).\n";
                }

                return status == 0 && transferred == static_cast<int>(packet.size());
            }

            std::vector<unsigned char> Drain(int timeoutMs) override
            {
                return DrainUntil(timeoutMs, {});
            }

            std::vector<unsigned char> DrainUntil(
                int timeoutMs, const std::function<bool(const std::vector<unsigned char>&)>& complete) override
            {
                // timeoutMs bounds only the wait for the first bytes; follow-up
                // reads collect the rest of an already-flowing burst.
                //
                // Unlike usbprint.sys, libusb_bulk_transfer genuinely blocks
                // until data arrives or the window expires, so one read per
                // window is enough - no re-post polling here.
                std::vector<unsigned char> data;
                unsigned char buffer[kDrainReadChunkBytes];

                // libusb reads a timeout of 0 as "block forever", which is the
                // one thing ITransport::Drain must never do - a poll would hang
                // the process with no way out. Clamp to the shortest real wait.
                unsigned int readTimeoutMs = (timeoutMs > 0) ? static_cast<unsigned int>(timeoutMs) : 1;

                const auto start = std::chrono::steady_clock::now();
                const auto sinceStartMs = [&]() {
                    return std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start).count();
                };

                int dataReads = 0;
                int lastStatus = 0;
                long long firstDataMs = -1;

                for (int reads = 0; reads < kMaxDrainReads && data.size() < kMaxDrainBytes; ++reads)
                {
                    int received = 0;
                    int status = libusb_bulk_transfer(handle_, epIn_,
                        buffer, sizeof(buffer), &received, readTimeoutMs);
                    lastStatus = status;

                    if (received > 0)
                    {
                        if (firstDataMs < 0)
                            firstDataMs = sinceStartMs();

                        trace_ << "[io] IN " << received << " bytes at +" << sinceStartMs()
                               << " ms (" << libusb_error_name(status) << ").\n";

                        data.insert(data.end(), buffer, buffer + received);
                        ++dataReads;
                    }

                    if (status != 0 || received == 0)
                        break;

                    if (complete && complete(data))
                        break; // the caller has what it waits for

                    readTimeoutMs = kDrainFollowUpTimeoutMs;
                }

                trace_ << "[io] Drain summary: " << data.size() << " bytes in " << dataReads
                       << " data read(s) over " << sinceStartMs() << " ms (first-byte window "
                       << timeoutMs << " ms); ";
                if (firstDataMs >= 0)
                    trace_ << "first data at +" << firstDataMs << " ms; ";
                else
                    trace_ << "no data arrived; ";
                trace_ << "last status: " << libusb_error_name(lastStatus) << ".\n";

                // Logged here rather than at the call sites: a caller may
                // discard a drain without ever looking at it.
                if (!data.empty())
                    trace_ << "[io] IN payload (" << data.size() << " bytes):\n"
                           << format::HexDumpCapped(data.data(), data.size(), format::kTraceDumpCapBytes);

                return data;
            }

        private:
            libusb_device_handle* handle_;
            unsigned char epIn_;
            unsigned char epOut_;
            std::ostream& trace_;
        };

        // Printer class first, vendor-specific as fallback; each candidate
        // needs both a bulk IN and a bulk OUT endpoint.
        std::vector<LibusbCandidate> CollectCandidates(libusb_device** devs, ssize_t cnt)
        {
            std::vector<LibusbCandidate> candidates;

            for (ssize_t i = 0; i < cnt; i++)
            {
                libusb_device_descriptor desc;

                if (libusb_get_device_descriptor(devs[i], &desc) < 0)
                    continue;

                if (desc.idVendor != usb::EPSON_VID)
                    continue;

                libusb_config_descriptor* config = nullptr;
                if (libusb_get_active_config_descriptor(devs[i], &config) != 0 || !config)
                    continue;

                for (int iface_idx = 0; iface_idx < config->bNumInterfaces; iface_idx++)
                {
                    const libusb_interface_descriptor* interdesc = &config->interface[iface_idx].altsetting[0];

                    if (interdesc->bInterfaceClass != LIBUSB_CLASS_PRINTER
                        && interdesc->bInterfaceClass != LIBUSB_CLASS_VENDOR_SPEC)
                        continue;

                    unsigned char ep_in = 0;
                    unsigned char ep_out = 0;

                    for (int e = 0; e < interdesc->bNumEndpoints; e++)
                    {
                        const libusb_endpoint_descriptor* epdesc = &interdesc->endpoint[e];
                        if ((epdesc->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK)
                        {
                            if (epdesc->bEndpointAddress & LIBUSB_ENDPOINT_IN)
                                ep_in = epdesc->bEndpointAddress;
                            else
                                ep_out = epdesc->bEndpointAddress;
                        }
                    }

                    if (ep_in != 0 && ep_out != 0)
                    {
                        LibusbCandidate cand;
                        cand.device = devs[i];
                        cand.pid = desc.idProduct;
                        // bInterfaceNumber, not the descriptor's array index:
                        // claim, kernel-driver detach and the GET_DEVICE_ID
                        // wIndex all address the interface by its own number,
                        // and on a composite device whose printer function is
                        // not first in the configuration descriptor the two
                        // differ. The Windows backend reports mi_XX here.
                        cand.interfaceNumber = interdesc->bInterfaceNumber;
                        cand.epIn = ep_in;
                        cand.epOut = ep_out;
                        cand.printerClass = (interdesc->bInterfaceClass == LIBUSB_CLASS_PRINTER);
                        candidates.push_back(cand);
                    }
                }

                libusb_free_config_descriptor(config);
            }

            std::stable_sort(candidates.begin(), candidates.end(),
                [](const LibusbCandidate& a, const LibusbCandidate& b)
                {
                    if (a.printerClass != b.printerClass)
                        return a.printerClass;
                    return a.interfaceNumber < b.interfaceNumber;
                });

            return candidates;
        }

        // `error` is libusb's code for the step that failed.
        bool OpenCandidate(const LibusbCandidate& cand, OpenInterface& open, int& error)
        {
            if (cand.preopened)
            {
                error = libusb_claim_interface(cand.preopened, cand.interfaceNumber);
                if (error < 0)
                {
                    log::Log(log::Level::Warning, log::Stage::Detect, "usb.claim_failed",
                             "[!] Failed to claim USB interface " + std::to_string(cand.interfaceNumber) + ".");
                    return false;
                }

                open.handle = cand.preopened;
                open.interfaceNumber = cand.interfaceNumber;
                open.borrowed = true;
                return true;
            }

            libusb_device_handle* handle = nullptr;
            error = libusb_open(cand.device, &handle);
            if (error != 0)
                return false;

            bool detached = false;
            if (libusb_kernel_driver_active(handle, cand.interfaceNumber) == 1)
            {
                log::Log(log::Level::Info, log::Stage::Detect, "usb.kernel_driver_detach",
                         "Detaching kernel driver (CUPS) for exclusive access...");
                if (libusb_detach_kernel_driver(handle, cand.interfaceNumber) == 0)
                    detached = true;
            }

            error = libusb_claim_interface(handle, cand.interfaceNumber);
            if (error < 0)
            {
                log::Log(log::Level::Warning, log::Stage::Detect, "usb.claim_failed",
                         "[!] Failed to claim USB interface " + std::to_string(cand.interfaceNumber) + ".");

                if (detached)
                    libusb_attach_kernel_driver(handle, cand.interfaceNumber);

                libusb_close(handle);
                return false;
            }

            open.handle = handle;
            open.interfaceNumber = cand.interfaceNumber;
            open.detachedKernelDriver = detached;
            return true;
        }

        void CloseCandidate(OpenInterface& open)
        {
            if (!open.handle)
                return;

            libusb_release_interface(open.handle, open.interfaceNumber);

            if (open.borrowed)
            {
                open = OpenInterface{};
                return;
            }

            // Only hand the interface back to the kernel (CUPS) if we were the
            // ones who detached it; re-attaching a driver that was never bound
            // can bind usblp to an interface the user intentionally left free.
            if (open.detachedKernelDriver)
                libusb_attach_kernel_driver(open.handle, open.interfaceNumber);

            libusb_close(open.handle);
            open = OpenInterface{};
        }

        // GET_DEVICE_ID is a printer-class request, so vendor-specific
        // interfaces return "" rather than being asked.
        std::string QueryCandidateDeviceId(const LibusbCandidate& cand, int& openError, std::ostream& trace)
        {
            if (!cand.printerClass)
                return "";

            OpenInterface open;
            if (!OpenCandidate(cand, open, openError))
            {
                trace << "[!] Device ID query: could not open/claim interface " << cand.interfaceNumber << " ("
                      << libusb_error_name(openError) << ").\n";
                return "";
            }

            // USB printer class GET_DEVICE_ID: class request 0 on the
            // interface, wIndex = (interface << 8) | alternate setting (0).
            unsigned char buffer[2048] = { 0 };
            const int received = libusb_control_transfer(open.handle,
                LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
                0 /* GET_DEVICE_ID */, 0 /* config */,
                static_cast<uint16_t>(cand.interfaceNumber << 8),
                buffer, sizeof(buffer), kDeviceIdTimeoutMs);

            CloseCandidate(open);

            if (received <= 0)
            {
                trace << "[!] GET_DEVICE_ID failed on interface " << cand.interfaceNumber << " (status " << received << ").\n";
                return "";
            }

            return deviceid::ExtractString(buffer, static_cast<size_t>(received));
        }

        class LibusbBackend final : public usb::Backend
        {
        public:
            explicit LibusbBackend(std::ostream& trace) : trace_(trace)
            {
#ifdef __ANDROID__
                libusb_set_option(nullptr, LIBUSB_OPTION_NO_DEVICE_DISCOVERY);
#endif
                if (libusb_init(nullptr) < 0)
                {
                    log::Log(log::Level::Error, log::Stage::Detect, "usb.libusb_init_failed", "Failed to initialize libusb.");
                    initError_ = "Failed to initialize libusb.";
                    return;
                }
                inited_ = true;

#ifdef __ANDROID__
                std::vector<int> fds;
                {
                    std::lock_guard<std::mutex> lock(g_androidFdMutex);
                    fds = g_androidFds;
                }

                for (int fd : fds)
                {
                    libusb_device_handle* handle = nullptr;
                    if (libusb_wrap_sys_device(nullptr, static_cast<intptr_t>(fd), &handle) == 0 && handle)
                    {
                        wrapped_.push_back(handle);
                        wrappedDevices_.push_back(libusb_get_device(handle));
                    }
                    else
                    {
                        trace_ << "[!] The USB device the app handed over (fd " << fd << ") could not be used.\n";
                    }
                }

                if (wrapped_.empty())
                    initError_ = "No USB printer was handed over by the app: permission not granted, or none plugged in.";
#else
                deviceCount_ = libusb_get_device_list(nullptr, &devices_);
                if (deviceCount_ < 0)
                {
                    initError_ = "Failed to enumerate USB devices.";
                    devices_ = nullptr;
                }
#endif
            }

            ~LibusbBackend() override
            {
                Close();
                if (devices_)
                    libusb_free_device_list(devices_, 1);
                // Frees libusb's wrapper; the descriptor itself stays open.
                for (libusb_device_handle* handle : wrapped_)
                    libusb_close(handle);
                if (inited_)
                    libusb_exit(nullptr);
            }

            // Names the transport, not the OS: this also serves macOS, and
            // the vendor interfaces of a Windows run.
            const char* PlatformName() const override { return "libusb"; }

            const std::string& InitError() const override { return initError_; }

            std::vector<usb::Candidate> Enumerate() override
            {
                candidates_.clear();
                denied_.clear();
                if (devices_ && deviceCount_ > 0)
                    candidates_ = CollectCandidates(devices_, deviceCount_);

                if (!wrappedDevices_.empty())
                {
                    candidates_ = CollectCandidates(wrappedDevices_.data(), static_cast<ssize_t>(wrappedDevices_.size()));
                    for (LibusbCandidate& cand : candidates_)
                    {
                        for (size_t i = 0; i < wrappedDevices_.size(); ++i)
                        {
                            if (wrappedDevices_[i] == cand.device)
                                cand.preopened = wrapped_[i];
                        }
                    }
                }

                std::vector<usb::Candidate> out;
                for (std::size_t i = 0; i < candidates_.size(); ++i)
                {
                    usb::Candidate c;
                    c.ordinal = i;
                    c.className = candidates_[i].printerClass ? "PRINTER" : "VENDOR";
                    c.interfaceNumber = candidates_[i].interfaceNumber;
                    c.path = SummarizePath(candidates_[i]);
                    c.pid = FormatPid(candidates_[i].pid);
                    c.device = "usb:" + std::to_string(libusb_get_bus_number(candidates_[i].device)) + "-"
                             + std::to_string(libusb_get_device_address(candidates_[i].device));
                    out.push_back(c);
                }
                return out;
            }

            std::string Describe(std::size_t ordinal) const override
            {
                if (ordinal >= candidates_.size())
                    return "<invalid candidate>";

                const LibusbCandidate& cand = candidates_[ordinal];
                std::ostringstream text;
                text << "Interface " << cand.interfaceNumber
                     << (cand.printerClass ? " (Printer Class)" : " (Vendor-Specific Class)")
                     << " | Endpoint OUT: 0x" << std::hex << (int)cand.epOut
                     << " / IN: 0x" << (int)cand.epIn << std::dec
                     << " | VID 0x04B8 PID 0x" << FormatPid(cand.pid);
                return text.str();
            }

            ITransport* Open(std::size_t ordinal) override
            {
                if (ordinal >= candidates_.size())
                    return nullptr;

                int error = 0;
                if (!OpenCandidate(candidates_[ordinal], open_, error))
                {
                    NoteOpenError(ordinal, error);
                    trace_ << "[!] Could not open/claim interface " << candidates_[ordinal].interfaceNumber << " ("
                           << libusb_error_name(error) << ").\n";
                    return nullptr;
                }

                transport_ = std::make_unique<LibusbTransport>(open_.handle, candidates_[ordinal].epIn, candidates_[ordinal].epOut, trace_);
                return transport_.get();
            }

            void Close() override
            {
                transport_.reset();
                CloseCandidate(open_);
            }

            // The soft reset is a usbprint.sys concept; claiming the interface
            // already gives libusb an exclusive, clean pipe.
            bool SoftReset() override
            {
                trace_ << "[i] Soft reset skipped: libusb claims the interface exclusively, there is no usbprint.sys channel to clear.\n";
                return false;
            }

            // libusb reads block properly, so a silent handshake here means
            // the interface is genuinely mute - retrying it proves nothing.
            int AttemptsPerCandidate(std::size_t) const override { return 1; }

            std::string QueryDeviceId(std::size_t ordinal) override
            {
                if (ordinal >= candidates_.size())
                    return std::string();

                int openError = 0;
                const std::string deviceId = QueryCandidateDeviceId(candidates_[ordinal], openError, trace_);
                NoteOpenError(ordinal, openError);
                return deviceId;
            }

            bool AccessDenied(std::size_t ordinal) const override { return denied_.count(ordinal) != 0; }

            std::string DescribeOpenFailure(bool payloadRun) override
            {
                trace_ << "[FATAL] Could not open or claim any Epson interface" << (payloadRun ? "" : " for the query session") << ".\n";

                if (payloadRun)
                {
#ifdef _WIN32
                    // No sudo, and nothing to detach: usbprint.sys owns the
                    // printer-class interfaces by design, and the composite
                    // has already tried them.
                    log::Log(log::Level::Warning, log::Stage::Detect, "usb.claim_all_failed",
                             "[!] Found an Epson device but could not claim any interface "
                             "(close Epson Status Monitor and any pending print job, then try again).");
#else
                    log::Log(log::Level::Warning, log::Stage::Detect, "usb.claim_all_failed",
                             "[!] Found an Epson device but could not claim any interface (is another program using it? try running with sudo).");
#endif
                }

#if !defined(_WIN32) && !defined(__ANDROID__)
                if (!denied_.empty())
                {
                    // The payload run has said so above, in its own words.
                    if (!payloadRun)
                        log::Log(log::Level::Warning, log::Stage::Detect, "usb.access_denied",
                                 "[!] Found an Epson device, but this user is not allowed to open it. Run ewr with sudo"
#ifdef __linux__
                                 ",\n    or install the .deb or .rpm package: its udev rule gives you access"
#endif
                                 ".");
                    return "No permission to open the printer's USB device.";
                }
#endif

                return "Could not claim any Epson USB interface.";
            }

        private:
            static std::string FormatPid(uint16_t pid)
            {
                std::ostringstream text;
                text << std::hex << std::setfill('0') << std::setw(4) << pid;
                return text.str();
            }

            // On Windows an interface another driver owns is refused with the
            // same code, and there is no permission to ask for.
            void NoteOpenError(std::size_t ordinal, int error)
            {
#ifdef _WIN32
                (void)ordinal;
                (void)error;
#else
                if (error == LIBUSB_ERROR_ACCESS)
                    denied_.insert(ordinal);
#endif
            }

            static std::string SummarizePath(const LibusbCandidate& cand)
            {
                std::ostringstream path;
                path << "vid_04b8&pid_" << FormatPid(cand.pid) << "&if_" << cand.interfaceNumber;
                return path.str();
            }

            std::ostream& trace_;
            std::string initError_;
            bool inited_ = false;
            libusb_device** devices_ = nullptr;
            ssize_t deviceCount_ = 0;
            std::vector<libusb_device_handle*> wrapped_;
            std::vector<libusb_device*> wrappedDevices_;
            // Ordinals the system refused to open for lack of permission.
            std::set<std::size_t> denied_;
            std::vector<LibusbCandidate> candidates_;
            OpenInterface open_;
            std::unique_ptr<LibusbTransport> transport_;
        };

    } // namespace

    std::unique_ptr<usb::Backend> usb::CreateLibusbBackend(std::ostream& trace)
    {
        return std::make_unique<LibusbBackend>(trace);
    }

#ifndef _WIN32
    // Windows takes usb::CreateBackend from usb_composite.cpp instead.
    std::unique_ptr<usb::Backend> usb::CreateBackend(std::ostream& trace)
    {
        return usb::CreateLibusbBackend(trace);
    }
#endif

} // namespace ewr
