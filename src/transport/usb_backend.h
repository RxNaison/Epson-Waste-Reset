#pragma once
#include "ewr/gateway.h"
#include "transport/transport.h"

#include <cstddef>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

namespace ewr::usb {

    // Platform-neutral view of one interface, in fallback order. The backend
    // keeps its own state (device paths, endpoint addresses) keyed by
    // `ordinal`; nothing platform-specific crosses this struct.
    struct Candidate
    {
        std::size_t ordinal = 0;
        // Windows: setup class (USBPRINT, IMAGE, ...); Linux: PRINTER/VENDOR.
        std::string className;
        // mi_XX / bInterfaceNumber; -1 when unknown.
        int interfaceNumber = -1;
        // Windows: OS device path. Linux: a vid/pid/interface summary.
        std::string path;
        // Four lowercase hex digits, or "UNKNOWN" when unparsable.
        std::string pid;
        // UsbDevice::id of the printer it belongs to; empty when unknown.
        std::string device;
        // Windows usbprint only: the spooler port ("USB001") and the queues
        // printing to it. Empty elsewhere.
        std::string port;
        std::vector<PrintQueue> queues;
    };

    std::vector<PrintQueue> QueuesOnPort(const std::vector<PrintQueue>& queues, const std::string& port);

    // UsbDevice::id from a Windows device path. The functions of one composite
    // printer share their instance id up to its last '&': an L3350 lists
    // "7&3e018a6&0&0000" and "7&3e018a6&0&0001".
    std::string DeviceFromWindowsPath(const std::string& path);

    // How many printers the candidates belong to, as far as they tell.
    std::size_t CountDevices(const std::vector<Candidate>& candidates);

    // The candidates a session may use, in order, as indexes into
    // `candidates`: the pinned one, or those of one printer. Empty with
    // `error` set when the right printer is gone or cannot be told.
    std::vector<std::size_t> EligibleCandidates(const std::vector<Candidate>& candidates,
                                                const ExecutorOptions& options, std::string& error);

    // Platform seam for the driver loop in usb_driver.cpp. The driver owns
    // candidate iteration, pinning, retry-and-fallback and the trace
    // choreography; a backend owns enumeration, open/close and raw I/O.
    // usb_windows.cpp and usb_libusb.cpp each implement it; a Windows build
    // runs both behind the composite in usb_composite.cpp.
    class Backend
    {
    public:
        virtual ~Backend() = default;

        // "Windows" or "libusb"; used in trace-log banners and user messages.
        virtual const char* PlatformName() const = 0;

        // Non-empty aborts the run with this as the error.
        virtual const std::string& InitError() const = 0;

        // Best first. Writes discovery detail to the trace. Once per run.
        virtual std::vector<Candidate> Enumerate() = 0;

        virtual std::string Describe(std::size_t ordinal) const = 0;

        // Opens candidate `ordinal` and returns its transport, or nullptr
        // after tracing the failure. The transport stays valid until Close().
        virtual ITransport* Open(std::size_t ordinal) = 0;

        virtual void Close() = 0;

        // USB printer-class SOFT_RESET on the open interface (Windows:
        // IOCTL_USBPRINT_SOFT_RESET). The printer answers it by re-running
        // its own initialization, so the driver waits that out before the
        // next session. False when nothing was reset: this candidate's driver
        // has no such request, or it failed.
        virtual bool SoftReset() = 0;

        // Full sessions (Open -> handshake -> Close) on candidate `ordinal`
        // before the driver falls through to the next. usbprint: 2, libusb: 1,
        // and a Windows run carries both - hence per candidate, not per
        // backend. There is no in-place retry: a failed session is always
        // closed first, so the second attempt inherits nothing from the first.
        // An interface that answered in D4 framing gets the spaced
        // sessionRestartAttempts instead (usb_driver.cpp).
        virtual int AttemptsPerCandidate(std::size_t ordinal) const = 0;

        // "" when the candidate's class cannot answer.
        virtual std::string QueryDeviceId(std::size_t ordinal) = 0;

        // Whether the system refused to open candidate `ordinal` for lack of
        // permission, on any attempt so far.
        virtual bool AccessDenied(std::size_t ordinal) const
        {
            (void)ordinal;
            return false;
        }

        // No candidate opened at all: writes the trace diagnosis, emits the
        // user-facing hints (busy Status Monitor, sudo, ...), returns the error.
        virtual std::string DescribeOpenFailure(bool payloadRun) = 0;
    };

    // `trace` is the run's single open trace stream and must outlive the
    // backend, which must never reopen ewr_trace.log itself.
    std::unique_ptr<Backend> CreateBackend(std::ostream& trace);

    struct BackendMember
    {
        std::unique_ptr<Backend> backend;
        // Prefixed onto this member's class names ("libusb:VENDOR"). Empty
        // leaves them as the member reported them.
        std::string tag;
    };

    // Candidates concatenate in member order, the first member to list an
    // interface keeps it, and every ordinal routes back to its owner. Only
    // Windows composes (usbprint.sys + libusb).
    std::unique_ptr<Backend> CreateCompositeBackend(std::vector<BackendMember> members,
                                                    std::ostream& trace);

} // namespace ewr::usb
