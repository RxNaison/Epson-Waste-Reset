#include "ewr/usb.h"
#include "transport/usb_driver.h"
#include "protocol/ctrl.h"
#include "protocol/d4session.h"
#include "ewr/format.h"
#include "transport/usb_backend.h"
#include "transport/usb_timing.h"
#include "protocol/executor.h"
#include "ewr/database.h"
#include "ewr/log.h"
#include "ewr/paths.h"
#include "ewr/status.h"
#include "ewr/version.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <memory>
#include <ostream>
#include <set>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>

// Platform-neutral driver loop for every USB entry point in usb.h.
//
// Candidate iteration, interface pinning, the fresh-session retry, the
// automatic fallback and the trace-log choreography all live here, once.
// Every attempt is a full session - open, handshake, close - never an
// in-place repair: resetting a live session desyncs the printer from the
// host-side channel state. The platform backends (usb_windows.cpp /
// usb_libusb.cpp, merged by usb_composite.cpp on Windows) only enumerate
// interfaces and move raw bytes; see ewr/usb_backend.h for the seam.

namespace ewr {

    namespace {

        // Prefixes every non-blank trace line with wall-clock milliseconds
        // since the run opened the log, so stalls, reply latencies and
        // timeout windows are readable straight from a field trace. Blank
        // lines stay unstamped so banners keep their shape.
        class TimestampBuf final : public std::streambuf
        {
        public:
            explicit TimestampBuf(std::streambuf* inner)
                : inner_(inner), start_(std::chrono::steady_clock::now()) {}

        protected:
            int overflow(int ch) override
            {
                if (ch == traits_type::eof())
                    return traits_type::not_eof(ch);

                if (atLineStart_ && ch != '\n')
                {
                    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start_).count();
                    char stamp[24];
                    const int len = snprintf(stamp, sizeof(stamp), "[+%6lld ms] ", ms);
                    if (len > 0)
                        inner_->sputn(stamp, len);
                }

                atLineStart_ = (ch == '\n');
                return inner_->sputc(traits_type::to_char_type(ch));
            }

            int sync() override { return inner_->pubsync(); }

        private:
            std::streambuf* inner_;
            std::chrono::steady_clock::time_point start_;
            bool atLineStart_ = true;
        };

        // The run's single trace stream: ewr_trace.log opened once per run,
        // every line wall-clock stamped via TimestampBuf. Declaration order
        // matters: file, then buf, then stream.
        struct TraceLog
        {
            explicit TraceLog(bool appendTraceLog)
                : file(paths::InDataDir("ewr_trace.log"),
                       appendTraceLog ? (std::ios::out | std::ios::app) : (std::ios::out | std::ios::trunc)),
                  buf(file.rdbuf()),
                  stream(&buf)
            {
            }

            std::ofstream file;
            TimestampBuf buf;
            std::ostream stream;
        };

        // The trace sink points into a TraceLog that dies with this run, while
        // log::Default() is process-global and outlives it. Anything that
        // leaves the executor call without removing the sink - a throw out of
        // a hex dump, a future early return - leaves that global holding a
        // pointer to a destroyed stream.
        class ScopedTraceSink
        {
        public:
            ScopedTraceSink(log::Reporter& reporter, std::ostream& trace)
                : reporter_(reporter)
                , id_(reporter.AddSink(log::OStreamSink(trace, log::Level::Trace)))
            {
            }

            ~ScopedTraceSink() { reporter_.RemoveSink(id_); }

            ScopedTraceSink(const ScopedTraceSink&) = delete;
            ScopedTraceSink& operator=(const ScopedTraceSink&) = delete;

        private:
            log::Reporter& reporter_;
            int id_;
        };

        // Same shape for the open interface: an attempt that leaves early must
        // not keep the device claimed. Close() is idempotent, so the normal
        // path still closes exactly where it always did and the destructor
        // only covers the paths that never reach it.
        class ScopedBackendClose
        {
        public:
            explicit ScopedBackendClose(usb::Backend& backend) : backend_(backend) {}

            ~ScopedBackendClose() { Close(); }

            void Close()
            {
                if (closed_)
                    return;

                closed_ = true;
                backend_.Close();
            }

            ScopedBackendClose(const ScopedBackendClose&) = delete;
            ScopedBackendClose& operator=(const ScopedBackendClose&) = delete;

        private:
            usb::Backend& backend_;
            bool closed_ = false;
        };

        // The interface survey runs before any model is chosen, so only the
        // device sessions carry a context.
        void WriteTraceBanner(std::ostream& trace, const std::string& title,
                              const ExecutorOptions::TraceContext* context = nullptr)
        {
            trace << "==================================================\n";
            trace << title << "\n";
            trace << "EWR Version: " << EWR_VERSION << "\n";
            if (context)
                trace << exec::DescribeTraceContext(*context);
            trace << "==================================================\n\n";
        }

        // Enumeration plus pin validation, shared by the payload and query
        // runs. `order` gets the candidates this session may drive, and
        // `error` the user-facing reason on false.
        bool PrepareCandidates(usb::Backend& backend,
                               std::ostream& trace,
                               const ExecutorOptions& options,
                               std::vector<usb::Candidate>& candidates,
                               std::vector<std::size_t>& order,
                               bool& deviceFound,
                               std::string& error)
        {
            if (!backend.InitError().empty())
            {
                trace << "[!] " << backend.InitError() << "\n";
                error = backend.InitError();
                return false;
            }

            candidates = backend.Enumerate();

            if (candidates.empty())
            {
                trace << "[!] Auto-detection error: No Epson devices detected. Please verify USB connection, power state, and drivers.\n";
                error = "No Epson USB device detected.";
                return false;
            }

            deviceFound = true;

            const int pinned = options.interfaceCandidate;
            if (pinned >= 1 && pinned > static_cast<int>(candidates.size()))
            {
                trace << "[!] Interface pin " << pinned << " is out of range: only "
                      << candidates.size() << " Epson interface candidate(s) present.\n";
                log::Log(log::Level::Warning, log::Stage::Detect, "usb.interface_pin_invalid",
                         "[!] Interface " + std::to_string(pinned) + " does not exist: only "
                             + std::to_string(candidates.size()) + " Epson interface(s) were found. Run 'ewr --list' to see them.");
                error = "Requested interface candidate does not exist.";
                return false;
            }

            if (pinned >= 1)
                trace << "[i] Interface pin active: only candidate #" << pinned << " will be driven (no fallback).\n";

            order = usb::EligibleCandidates(candidates, options, error);
            if (order.empty())
            {
                // Nothing was sent to anyone: for the caller, its printer is
                // not there.
                deviceFound = false;
                trace << "[!] " << error << "\n";
                log::Log(log::Level::Error, log::Stage::Detect, "usb.wrong_printer", "[!] " + error);
                return false;
            }

            if (pinned < 1 && order.size() < candidates.size())
                trace << "[i] " << (candidates.size() - order.size())
                      << " interface(s) of another Epson printer are left alone.\n";

            return true;
        }

        void WriteSelectionDecision(std::ostream& trace, const usb::Backend& backend,
                                    const usb::Candidate& cand, std::size_t idx, std::size_t total)
        {
            trace << "\n[Selection Decision]\n";
            trace << "  Candidate:     " << (idx + 1) << " of " << total << "\n";
            trace << "  Interface:     " << backend.Describe(cand.ordinal) << "\n";
            trace << "  Product ID:    0x" << cand.pid << "\n\n";
        }

        // "usb:1-7" -> "usb:". Ids of two transports name one printer in two ways.
        std::string IdScheme(const std::string& id)
        {
            return id.substr(0, id.find(':') + 1);
        }

        bool PidKnown(const std::string& pid)
        {
            return !pid.empty() && pid != "UNKNOWN";
        }

        // Printers of product `pid` among the candidates. Each transport counts
        // its own; the highest count is the one that saw them all.
        std::size_t CountOfProduct(const std::vector<usb::Candidate>& candidates, const std::string& pid)
        {
            std::map<std::string, std::set<std::string>> idsByScheme;
            for (const usb::Candidate& cand : candidates)
            {
                if (cand.pid == pid && !cand.device.empty())
                    idsByScheme[IdScheme(cand.device)].insert(cand.device);
            }

            std::size_t count = 1;
            for (const auto& ids : idsByScheme)
                count = std::max(count, ids.second.size());
            return count;
        }

        // `twins`: more than one printer of this product is connected, so an
        // interface that cannot be compared may belong to the other one.
        bool SamePrinter(const UsbDevice& a, const UsbDevice& b, bool twins)
        {
            if (PidKnown(a.pid) && PidKnown(b.pid) && a.pid != b.pid)
                return false;

            if (!a.id.empty() && !b.id.empty() && IdScheme(a.id) == IdScheme(b.id))
                return a.id == b.id;

            return !twins;
        }

        // Shared by usb::ListInterfaces and usb::QueryDeviceId so both
        // run over one open trace stream.
        std::vector<usb::InterfaceInfo> SurveyInterfaces(usb::Backend& backend, std::ostream& trace)
        {
            std::vector<usb::InterfaceInfo> out;

            if (!backend.InitError().empty())
            {
                trace << "[!] Interface survey: " << backend.InitError() << "\n";
                return out;
            }

            const std::vector<usb::Candidate> candidates = backend.Enumerate();

            for (std::size_t idx = 0; idx < candidates.size(); ++idx)
            {
                const usb::Candidate& cand = candidates[idx];

                usb::InterfaceInfo info;
                info.index = static_cast<int>(idx) + 1;
                info.className = cand.className;
                info.interfaceNumber = cand.interfaceNumber;
                info.path = cand.path;
                info.deviceId = backend.QueryDeviceId(cand.ordinal);
                info.device = { cand.pid, cand.device };
                info.accessDenied = info.deviceId.empty() && backend.AccessDenied(cand.ordinal);

                if (!info.deviceId.empty())
                {
                    trace << "[i] IEEE 1284 device ID from " << backend.Describe(cand.ordinal) << ":\n";
                    trace << "    " << info.deviceId << "\n";
                }

                out.push_back(info);
            }

            if (out.empty())
                trace << "[i] Interface survey: no Epson (VID_04B8) interfaces present.\n";

            return out;
        }

        struct FallbackAttempt
        {
            bool attempted = false;
            bool success = false;
            size_t writesTotal = 0;
            size_t writesVerified = 0;
            std::string error;
        };

        // The non-D4 write paths, in the order they are tried on an interface
        // whose D4 handshake went nowhere.
        enum class NonD4Path
        {
            // Epson's own direct-control framing, after a packet-mode flush
            // sized from the device ID's DDS field.
            End4,
            // ESC/P Remote carrying the same '||' command. Stateless where the
            // other two are not: ESC @ before every write, one self-contained
            // block, nothing carried between attempts. It is the only path that
            // does not assume EWR owns the pipe - on Windows it never does,
            // since usbprint.sys cannot be detached and the spooler shares it.
            EscRemote,
        };

        struct PathLabels
        {
            const char* tag;          // trace prefix
            const char* attemptCode;  // event code for the attempt line
            const char* announce;     // user-facing line
        };

        PathLabels LabelsFor(NonD4Path path)
        {
            if (path == NonD4Path::End4)
            {
                return { "[END4]", "usb.end4_attempt",
                         "[!] D4 handshake silent - attempting the END4 direct-control fallback (no driver, no D4 framing)..." };
            }

            return { "[ESC/P]", "usb.esc_remote_attempt",
                     "[!] END4 silent as well - attempting the ESC/P Remote fallback (no handshake, no session)..." };
        }

        // Last resort on an interface whose D4 handshake stayed silent: some
        // composite ET-2xxx units answer a non-D4 direct-control path over the
        // same handle even when they never open a D4 channel.
        FallbackAttempt TryNonD4Fallback(usb::Backend& backend,
                                         const usb::Candidate& cand,
                                         const std::vector<std::vector<unsigned char>>& sequence,
                                         const ExecutorOptions& options,
                                         std::ostream& trace,
                                         NonD4Path path)
        {
            FallbackAttempt outcome;
            const PathLabels labels = LabelsFor(path);

            const std::vector<std::vector<unsigned char>> factoryCommands =
                ctrl::ExtractWriteCommands(sequence);
            if (factoryCommands.empty())
            {
                trace << labels.tag << " No factory EEPROM writes in this sequence; the fallback is not applicable.\n\n";
                return outcome; // attempted == false -> normal interface fallback continues
            }

            outcome.attempted = true;

            // The DDS flush length lives in the device ID, and that IOCTL needs
            // its own handle - so ask before opening this interface. ESC/P
            // Remote sends no flush and has no use for it.
            const std::string deviceId = (path == NonD4Path::End4)
                ? backend.QueryDeviceId(cand.ordinal)
                : std::string();

            trace << labels.tag << " D4 handshake stayed silent on " << backend.Describe(cand.ordinal)
                  << "; attempting a non-D4 direct-control fallback on this interface.\n";
            log::Log(log::Level::Info, log::Stage::Handshake, labels.attemptCode, labels.announce);

            ITransport* transport = backend.Open(cand.ordinal);
            if (!transport)
            {
                outcome.error = "Could not reopen the interface for the fallback.";
                trace << labels.tag << " " << outcome.error << "\n\n";
                return outcome;
            }

            ScopedBackendClose closeGuard(backend);

            log::Reporter& reporter = log::Default();
            exec::End4Result e4;
            {
                ScopedTraceSink traceSink(reporter, trace);
                e4 = (path == NonD4Path::End4)
                    ? exec::RunEnd4Sequence(*transport, deviceId, factoryCommands, reporter, options)
                    : exec::RunEscRemoteSequence(*transport, factoryCommands, reporter, options);
            }
            closeGuard.Close();

            outcome.success = e4.success;
            outcome.writesTotal = e4.writesTotal;
            outcome.writesVerified = e4.writesVerified;
            outcome.error = e4.error;

            trace << labels.tag << " Fallback result: "
                  << (e4.success
                          ? ("SUCCESS - " + std::to_string(e4.writesVerified) + "/" + std::to_string(e4.writesTotal) + " writes verified")
                          : ("FAILED - " + e4.error))
                  << "\n\n";

            return outcome;
        }

        // END4 first: it is Epson's own framing and the one the captures show.
        // ESC/P Remote follows because it assumes least about the transport,
        // so it is what is left standing when END4 draws nothing back. True
        // when one of them reset the counter, with `exec` carrying that outcome;
        // otherwise `exec` keeps its silent-handshake status, so the caller
        // still moves on, and takes the last path's reason.
        bool RunNonD4Fallbacks(usb::Backend& backend,
                               const usb::Candidate& cand,
                               const std::vector<std::vector<unsigned char>>& sequence,
                               const ExecutorOptions& options,
                               std::ostream& trace,
                               ExecutionResult& exec)
        {
            for (const NonD4Path path : { NonD4Path::End4, NonD4Path::EscRemote })
            {
                const FallbackAttempt attempt = TryNonD4Fallback(backend, cand, sequence, options, trace, path);
                if (!attempt.attempted)
                    return false; // no factory writes at all - neither path applies

                if (attempt.success)
                {
                    exec.success = true;
                    exec.handshakeFailed = false;
                    exec.writesTotal = attempt.writesTotal;
                    exec.writesVerified = attempt.writesVerified;
                    exec.error.clear();
                    log::Log(log::Level::Info, log::Stage::Write, "usb.fallback_success",
                             "[SUCCESS] Direct-control fallback reset the counter ("
                                 + std::to_string(attempt.writesVerified) + "/"
                                 + std::to_string(attempt.writesTotal) + " writes verified).");
                    return true;
                }

                exec.error = attempt.error;
            }

            return false;
        }

        // How many fresh sessions one candidate gets, and the wait before each.
        // An interface whose D4 engine answered the EJL enter has paused when
        // its handshake then fails, not refused: an EP-706A left two
        // back-to-back Inits unanswered and was answering again two seconds
        // after the second gave up (#68). Such an interface gets the doubling
        // wait a session restart gets. One that never answered in D4 keeps the
        // backend's quick attempts, so a wrong interface still falls through fast.
        class FreshSessionPacer
        {
        public:
            FreshSessionPacer(const ExecutorOptions& options, int quickAttempts)
                : quick_(std::max(quickAttempts, 1))
                , paced_(std::max(quick_, options.sessionRestartAttempts))
                , waitMs_(std::max(options.sessionRestartBackoffMs, 0))
            {
            }

            int Limit() const { return d4Answered_ ? paced_ : quick_; }

            bool D4Answered() const { return d4Answered_; }

            // After attempt `done` (1-based) failed its handshake: false once
            // the candidate is spent, otherwise waits out what is due first.
            bool Again(int done, bool d4Answered, std::ostream& trace)
            {
                d4Answered_ = d4Answered_ || d4Answered;
                if (done >= Limit())
                    return false;

                if (!d4Answered_)
                {
                    trace << "[!] Handshake silent - retrying this interface with a brand-new session (fresh open).\n";
                    return true;
                }

                if (!announced_)
                {
                    announced_ = true;
                    log::Log(log::Level::Info, log::Stage::Handshake, "d4.session_recovering",
                             "[!] The printer stopped answering - waiting for it to come back...");
                }

                trace << "[!] This interface answered in IEEE 1284.4 framing, so its failed handshake is a pause."
                      << " Waiting " << waitMs_ << " ms before fresh session attempt " << (done + 1)
                      << " of " << Limit() << ".\n";

                if (waitMs_ > 0)
                    std::this_thread::sleep_for(std::chrono::milliseconds(waitMs_));

                waitMs_ *= 2;
                return true;
            }

        private:
            int quick_;
            int paced_;
            int waitMs_;
            bool d4Answered_ = false;
            bool announced_ = false;
        };

        // The printer has finished initializing: it is ready, or reporting
        // the error it is really in.
        bool IsRestingState(const PrinterStatus& status)
        {
            constexpr int kStateError = 0x00;
            constexpr int kStateIdle = 0x04;
            return status.valid && (status.stateCode == kStateError || status.stateCode == kStateIdle);
        }

        // --usb-soft-reset. The printer answers the reset by re-running its
        // initialization: an R220 reports BUSY, then WAITING, and its real
        // state (INK OUT) only ~38 s later, with the active error missing from
        // every report until then. Earlier builds sent the handshake in the
        // same millisecond as the reset, and reset again on every reopen,
        // restarting that initialization each time. So: reset once, on a
        // handle of its own, then poll '@BDC ST2' on fresh sessions until the
        // printer reports a resting state.
        void SoftResetAndSettle(usb::Backend& backend, const usb::Candidate& cand,
                                const ExecutorOptions& options, std::ostream& trace)
        {
            if (!backend.Open(cand.ordinal))
                return;

            bool reset = false;
            {
                ScopedBackendClose closeGuard(backend);
                reset = backend.SoftReset();
            }

            if (!reset)
                return;

            const int limitMs = usb::timing::kSoftResetSettleTimeoutMs;
            log::Log(log::Level::Info, log::Stage::Detect, "usb.soft_reset_wait",
                     "[i] USB soft reset sent. Waiting for the printer to finish initializing (up to "
                         + std::to_string(limitMs / 1000) + " s)...",
                     { { "limit_ms", std::to_string(limitMs) } });

            // Trace only: finding the printer mid-initialization is the
            // expected answer here, not something to show the user.
            log::Reporter pollReporter;
            pollReporter.AddSink(log::OStreamSink(trace, log::Level::Trace));

            // ST2 is generated, not replayed, so the session core is safe
            // even on a replay run.
            ExecutorOptions pollOptions = options;
            pollOptions.useSessionLayer = true;

            const auto start = std::chrono::steady_clock::now();
            for (int poll = 1;; ++poll)
            {
                PrinterStatus status;
                if (ITransport* transport = backend.Open(cand.ordinal))
                {
                    ScopedBackendClose closeGuard(backend);
                    const QuerySessionResult result = exec::RunQuerySession(*transport,
                        d4::Handshake(),
                        { ctrl::StatusQueryPacket() },
                        pollReporter, pollOptions);

                    if (!result.replies.empty())
                        status = ctrl::ParseStatusReply(result.replies[0]);
                }

                const long long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - start).count();

                trace << "[RESET] Settle poll " << poll << " at +" << elapsedMs << " ms: "
                      << (status.valid ? status.stateName : std::string("no status reply"))
                      << (status.hasError ? " / " + status.errorName : std::string()) << "\n";

                if (IsRestingState(status))
                {
                    log::Log(log::Level::Info, log::Stage::Detect, "usb.soft_reset_settled",
                             "[i] Printer finished initializing after " + std::to_string(elapsedMs / 1000) + " s.",
                             { { "elapsed_ms", std::to_string(elapsedMs) } });
                    return;
                }

                if (elapsedMs >= limitMs)
                {
                    log::Log(log::Level::Warning, log::Stage::Detect, "usb.soft_reset_settle_timeout",
                             "[!] The printer was still initializing after " + std::to_string(limitMs / 1000)
                                 + " s. Continuing, but its status report may not show an active error yet.",
                             { { "limit_ms", std::to_string(limitMs) }, { "elapsed_ms", std::to_string(elapsedMs) } });
                    return;
                }

                std::this_thread::sleep_for(std::chrono::milliseconds(usb::timing::kSoftResetPollIntervalMs));
            }
        }

        std::string Lowercase(std::string text)
        {
            std::transform(text.begin(), text.end(), text.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return text;
        }

        std::string Trim(const std::string& text)
        {
            const std::size_t first = text.find_first_not_of(" \t");
            if (first == std::string::npos)
                return std::string();

            return text.substr(first, text.find_last_not_of(" \t") - first + 1);
        }

        void NoteSilentPort(SilentPortQueues& note, const usb::Candidate& cand, bool handshakeFailed)
        {
            if (handshakeFailed && note.port.empty() && !cand.port.empty())
                note = { cand.port, cand.queues };
        }

        // A later interface that answered makes the silent one beside the point.
        void SettleSilentPort(SilentPortQueues& note, bool runEndedSilent, std::ostream& trace)
        {
            if (!runEndedSilent)
            {
                note = {};
                return;
            }

            for (const PrintQueue& queue : note.queues)
            {
                if (queue.waitingJobs > 0)
                    trace << "[!] Silent on " << note.port << " with " << queue.waitingJobs
                          << " job(s) waiting in print queue \"" << queue.name << "\".\n";

                if (usb::IsReadyPrintDriver(queue.driver))
                    trace << "[!] Silent on " << note.port << ", where print queue \"" << queue.name
                          << "\" is a Ready Print one (Microsoft IPP Class Driver).\n";
            }
        }

    } // namespace

    std::string usb::DeviceFromWindowsPath(const std::string& path)
    {
        // \\?\usb#vid_04b8&pid_1407&mi_01#7&3e018a6&0&0001#{class guid}
        const std::string lower = Lowercase(path);
        const std::size_t hardware = lower.find('#');
        if (hardware == std::string::npos)
            return std::string();

        const std::size_t instance = lower.find('#', hardware + 1);
        if (instance == std::string::npos)
            return std::string();

        const std::size_t end = lower.find('#', instance + 1);
        std::string id = lower.substr(instance + 1, end == std::string::npos ? end : end - instance - 1);

        if (lower.substr(hardware, instance - hardware).find("&mi_") != std::string::npos)
        {
            const std::size_t function = id.rfind('&');
            if (function == std::string::npos)
                return std::string();
            id.resize(function);
        }

        return id.empty() ? std::string() : "win:" + id;
    }

    std::size_t usb::CountDevices(const std::vector<usb::Candidate>& candidates)
    {
        std::set<std::string> products;
        for (const usb::Candidate& cand : candidates)
        {
            if (PidKnown(cand.pid))
                products.insert(cand.pid);
        }

        if (products.empty())
            return candidates.empty() ? 0 : 1;

        std::size_t count = 0;
        for (const std::string& pid : products)
            count += CountOfProduct(candidates, pid);
        return count;
    }

    std::vector<std::size_t> usb::EligibleCandidates(const std::vector<usb::Candidate>& candidates,
                                                     const ExecutorOptions& options, std::string& error)
    {
        std::vector<std::size_t> order;

        if (options.interfaceCandidate >= 1)
        {
            if (options.interfaceCandidate <= static_cast<int>(candidates.size()))
                order.push_back(static_cast<std::size_t>(options.interfaceCandidate) - 1);
            else
                error = "Requested interface candidate does not exist.";
            return order;
        }

        const std::size_t devices = CountDevices(candidates);

        if (options.usbDevice.Known())
        {
            for (std::size_t idx = 0; idx < candidates.size(); ++idx)
            {
                const usb::Candidate& cand = candidates[idx];
                if (SamePrinter(options.usbDevice, { cand.pid, cand.device }, CountOfProduct(candidates, cand.pid) > 1))
                    order.push_back(idx);
            }

            // Unplugged and back, a printer has a new id. Alone and the same
            // product, it is taken for the one that was there.
            if (order.empty() && devices == 1
                && SamePrinter({ options.usbDevice.pid, "" }, { candidates[0].pid, "" }, false))
            {
                for (std::size_t idx = 0; idx < candidates.size(); ++idx)
                    order.push_back(idx);
            }

            if (order.empty())
                error = "The printer this run was talking to is no longer connected, and another Epson printer is."
                        " Nothing was sent to it.";
            return order;
        }

        if (options.singleDevice && devices > 1)
        {
            error = "More than one Epson printer is connected by USB, and EWR cannot tell which one is meant."
                    " Unplug the others, or choose one with --interface (ewr --list shows the numbers).";
            return order;
        }

        for (std::size_t idx = 0; idx < candidates.size(); ++idx)
            order.push_back(idx);
        return order;
    }

    std::vector<PrintQueue> usb::QueuesOnPort(const std::vector<PrintQueue>& queues, const std::string& port)
    {
        std::vector<PrintQueue> out;
        if (port.empty())
            return out;

        const std::string wanted = Lowercase(port);

        for (const PrintQueue& queue : queues)
        {
            std::size_t start = 0;
            while (start <= queue.ports.size())
            {
                const std::size_t comma = std::min(queue.ports.find(',', start), queue.ports.size());
                if (Lowercase(Trim(queue.ports.substr(start, comma - start))) == wanted)
                {
                    out.push_back(queue);
                    break;
                }

                start = comma + 1;
            }
        }

        return out;
    }

    bool usb::IsReadyPrintDriver(const std::string& driver)
    {
        return Lowercase(Trim(driver)) == "microsoft ipp class driver";
    }

    ResetRunResult usb::RunSequence(const std::vector<std::vector<unsigned char>>& sequence,
                                                      const ExecutorOptions& options,
                                                      bool appendTraceLog)
    {
        TraceLog traceLog(appendTraceLog);
        std::unique_ptr<usb::Backend> backend = usb::CreateBackend(traceLog.stream);
        return usb::RunSequence(*backend, traceLog.stream, sequence, options);
    }

    ResetRunResult usb::RunSequence(usb::Backend& backend, std::ostream& trace,
                                    const std::vector<std::vector<unsigned char>>& sequence,
                                    const ExecutorOptions& options)
    {
        ResetRunResult run;

        WriteTraceBanner(trace, std::string("EWR HARDWARE TRACE LOG (") + backend.PlatformName() + ")", &options.trace);

        // A write never moves on to another printer.
        ExecutorOptions guarded = options;
        guarded.singleDevice = true;

        std::vector<usb::Candidate> candidates;
        std::vector<std::size_t> order;
        if (!PrepareCandidates(backend, trace, guarded, candidates, order, run.deviceFound, run.exec.error))
        {
            run.refused = !candidates.empty() && !run.deviceFound;
            return run;
        }

        const int pinned = options.interfaceCandidate;

        // Once per run, on the first interface whose D4 handshake goes silent.
        bool fallbackAttempted = false;

        log::Log(log::Level::Info, log::Stage::Detect, "usb.device_detected",
                 "[SUCCESS] Auto-detected Epson Printer (PID: " + candidates[order[0]].pid + ")");
        log::Log(log::Level::Info, log::Stage::General, "usb.sequence_begin",
                 std::string("\nExecuting universal ") + backend.PlatformName() + " hardware state machine...");
        log::Log(log::Level::Info, log::Stage::General, "usb.trace_log",
                 "[i] Saving hardware trace to ewr_trace.log for diagnostics.");

        for (std::size_t turn = 0; turn < order.size(); ++turn)
        {
            const std::size_t idx = order[turn];
            const usb::Candidate& cand = candidates[idx];

            WriteSelectionDecision(trace, backend, cand, idx, candidates.size());

            if (options.usbSoftReset)
                SoftResetAndSettle(backend, cand, options, trace);

            // A silent handshake is never repaired on a live handle: the retry
            // is a brand-new session that inherits nothing from the failed one.
            ExecutionResult result;
            bool opened = false;
            FreshSessionPacer pacer(options, backend.AttemptsPerCandidate(cand.ordinal));
            for (int attempt = 1;; ++attempt)
            {
                trace << "[Session] Candidate " << (idx + 1) << " of " << candidates.size()
                      << ", attempt " << attempt << " of " << pacer.Limit()
                      << ": starting a fresh session.\n";

                ITransport* transport = backend.Open(cand.ordinal);
                if (!transport)
                    break;

                opened = true;

                trace << "\n==================================================\n";
                trace << "BEGIN PAYLOAD SEQUENCE EXECUTION\n";
                trace << "Interface:     " << backend.Describe(cand.ordinal) << "\n";
                trace << "Total Packets: " << sequence.size() << "\n";
                trace << "==================================================\n\n";

                ScopedBackendClose closeGuard(backend);

                // Host sinks plus this run's trace file, at Trace level so the
                // file gets full hex detail alongside the user-facing lines.
                log::Reporter& reporter = log::Default();
                {
                    ScopedTraceSink traceSink(reporter, trace);
                    result = exec::RunSequence(*transport, sequence, reporter, options);
                }

                trace << "==================================================\n";
                trace << "SEQUENCE COMPLETE\n";
                trace << "Data packets sent:  " << result.packetsSent << " (sequence: " << sequence.size() << " packets incl. handshake/credit)\n";
                trace << "EEPROM writes:      " << result.writesVerified << " verified / " << result.writesTotal << " total\n";
                trace << "Result:             " << (result.success ? "SUCCESS" : ("FAILED - " + result.error)) << "\n";
                trace << "==================================================\n";

                closeGuard.Close();
                log::Log(log::Level::Info, log::Stage::General, "usb.lock_released", "Hardware lock released.");

                if (!result.handshakeFailed || !pacer.Again(attempt, result.d4Answered, trace))
                    break;
            }

            if (!opened)
                continue;

            run.candidatesTried++;
            run.exec = result;
            NoteSilentPort(run.silentPort, cand, result.handshakeFailed);

            // The handshake failed: try the non-D4 paths on this same interface
            // before moving to the next candidate. Once per run, on the first
            // such interface. One that answered in D4 framing uses up that turn
            // without them: it is a D4 engine that paused, and all END4's flush
            // ever drew from one was a malformed-packet error (#68).
            if (result.handshakeFailed && !fallbackAttempted)
            {
                fallbackAttempted = true;

                // Both carry keyed '||' writes; a JIG write has no form in either.
                if (options.jigMode)
                    trace << "[i] END4 and ESC/P Remote skipped: JIG writes have no form in either.\n";
                else if (pacer.D4Answered())
                    trace << "[i] END4 and ESC/P Remote skipped: this interface answered in IEEE 1284.4 framing.\n";
                else if (RunNonD4Fallbacks(backend, cand, sequence, options, trace, run.exec))
                    break;
            }

            if (result.handshakeFailed && turn + 1 < order.size())
            {
                log::Log(log::Level::Info, log::Stage::Handshake, "usb.interface_fallback",
                         "[!] Interface " + std::to_string(idx + 1) + "/" + std::to_string(candidates.size())
                             + " did not answer. Trying the next USB interface...");
                trace << "[!] Handshake failed on this interface. Trying the next USB interface candidate.\n\n";
                continue;
            }

            if (result.handshakeFailed && pinned >= 1)
                trace << "[!] Handshake failed on the pinned interface. Interface fallback is disabled by the pin.\n\n";

            break;
        }

        if (run.candidatesTried == 0)
        {
            run.exec.error = backend.DescribeOpenFailure(true);
            return run;
        }

        SettleSilentPort(run.silentPort, run.exec.handshakeFailed, trace);

        if (!run.exec.success)
        {
            log::Log(log::Level::Error, log::Stage::Write, "usb.reset_not_confirmed",
                     "\n[ERROR] " + run.exec.error + "\n[!] The waste counter was NOT confirmed as reset.\n    Check ewr_trace.log for the full hardware trace.");
        }

        return run;
    }

    QueryRunResult usb::RunQuerySession(const std::vector<std::vector<unsigned char>>& handshake,
                                                   const std::vector<std::vector<unsigned char>>& queries,
                                                   const ExecutorOptions& options,
                                                   bool appendTraceLog)
    {
        TraceLog traceLog(appendTraceLog);
        std::unique_ptr<usb::Backend> backend = usb::CreateBackend(traceLog.stream);
        return usb::RunQuerySession(*backend, traceLog.stream, handshake, queries, options);
    }

    QueryRunResult usb::RunQuerySession(usb::Backend& backend, std::ostream& trace,
                                        const std::vector<std::vector<unsigned char>>& handshake,
                                        const std::vector<std::vector<unsigned char>>& queries,
                                        const ExecutorOptions& options)
    {
        QueryRunResult run;

        WriteTraceBanner(trace, std::string("EWR STATUS/READ QUERY SESSION (") + backend.PlatformName() + ")", &options.trace);

        std::vector<usb::Candidate> candidates;
        std::vector<std::size_t> order;
        if (!PrepareCandidates(backend, trace, options, candidates, order, run.deviceFound, run.query.error))
            return run;

        const int pinned = options.interfaceCandidate;

        for (std::size_t turn = 0; turn < order.size(); ++turn)
        {
            const std::size_t idx = order[turn];
            const usb::Candidate& cand = candidates[idx];

            WriteSelectionDecision(trace, backend, cand, idx, candidates.size());

            if (options.usbSoftReset)
                SoftResetAndSettle(backend, cand, options, trace);

            QuerySessionResult result;
            bool opened = false;
            FreshSessionPacer pacer(options, backend.AttemptsPerCandidate(cand.ordinal));
            for (int attempt = 1;; ++attempt)
            {
                trace << "[Session] Candidate " << (idx + 1) << " of " << candidates.size()
                      << ", attempt " << attempt << " of " << pacer.Limit()
                      << ": starting a fresh session.\n";

                ITransport* transport = backend.Open(cand.ordinal);
                if (!transport)
                    break;

                opened = true;

                trace << "\n==================================================\n";
                trace << "BEGIN QUERY SESSION (read-only)\n";
                trace << "Interface:     " << backend.Describe(cand.ordinal) << "\n";
                trace << "Queries:       " << queries.size() << "\n";
                trace << "==================================================\n\n";

                ScopedBackendClose closeGuard(backend);

                log::Reporter& reporter = log::Default();
                {
                    ScopedTraceSink traceSink(reporter, trace);
                    result = exec::RunQuerySession(*transport, handshake, queries, reporter, options);
                }

                trace << "==================================================\n";
                trace << "QUERY SESSION COMPLETE\n";
                trace << "Packets sent:       " << result.packetsSent << "\n";
                trace << "Result:             " << (result.success ? "SUCCESS" : ("FAILED - " + result.error)) << "\n";
                trace << "==================================================\n";

                closeGuard.Close();

                // A status report the printer sent outside packet mode is an
                // answer from this interface (ExecutorOptions::acceptPlainStatus).
                const bool answered = !result.handshakeFailed || !result.plainStatus.empty();
                if (answered || !pacer.Again(attempt, result.d4Answered, trace))
                    break;
            }

            if (!opened)
                continue;

            run.candidatesTried++;
            run.query = result;
            const bool silent = result.handshakeFailed && result.plainStatus.empty();
            NoteSilentPort(run.silentPort, cand, silent);
            if (!silent)
                run.device = { cand.pid, cand.device };

            if (silent && turn + 1 < order.size())
            {
                trace << "[!] Handshake failed on this interface. Falling back to the next candidate.\n\n";
                continue;
            }

            if (silent && pinned >= 1)
                trace << "[!] Handshake failed on the pinned interface. Fallback is disabled by the interface pin.\n\n";

            break;
        }

        if (run.candidatesTried == 0)
            run.query.error = backend.DescribeOpenFailure(false);
        else
            SettleSilentPort(run.silentPort, run.query.handshakeFailed && run.query.plainStatus.empty(), trace);

        return run;
    }

    usb::PrintDataRunResult usb::SendPrintData(const std::vector<unsigned char>& data,
                                                 const ExecutorOptions& options,
                                                 bool appendTraceLog)
    {
        usb::PrintDataRunResult run;

        TraceLog traceLog(appendTraceLog);
        std::ostream& trace = traceLog.stream;
        std::unique_ptr<usb::Backend> backend = usb::CreateBackend(trace);

        WriteTraceBanner(trace, std::string("EWR PRINT DATA (") + backend->PlatformName() + ")", &options.trace);

        ExecutorOptions guarded = options;
        guarded.singleDevice = true;

        std::vector<usb::Candidate> candidates;
        std::vector<std::size_t> order;
        std::string error;
        if (!PrepareCandidates(*backend, trace, guarded, candidates, order, run.deviceFound, error))
        {
            run.error = error;
            return run;
        }

        bool opened = false;

        for (std::size_t turn = 0; turn < order.size() && !opened; ++turn)
        {
            const std::size_t idx = order[turn];
            const usb::Candidate& cand = candidates[idx];

            if (cand.className != "USBPRINT" && cand.className != "PRINTER")
            {
                trace << "[i] Candidate " << (idx + 1) << " (" << cand.className
                      << ") is not a printer-class interface; print data does not go there.\n";
                continue;
            }

            ITransport* transport = backend->Open(cand.ordinal);
            if (!transport)
                continue;

            opened = true;
            ScopedBackendClose closeGuard(*backend);

            trace << "\n==================================================\n";
            trace << "BEGIN PRINT DATA\n";
            trace << "Interface:     " << backend->Describe(cand.ordinal) << "\n";
            trace << "Bytes:         " << data.size() << "\n";
            trace << "==================================================\n";
            trace << format::HexDump(data.data(), data.size());

            run.sent = transport->Send(data);

            // Some firmware answers the packet-mode exit; take it so it
            // cannot be the first reply the next session sees.
            transport->Drain(300);

            trace << "PRINT DATA " << (run.sent ? "SENT" : "NOT ACCEPTED") << "\n";
            trace << "==================================================\n";
            closeGuard.Close();
        }

        if (!opened)
            run.error = "No printer-class USB interface could be opened for print data.";
        else if (!run.sent)
            run.error = "The printer did not accept the print data.";

        return run;
    }

    std::vector<usb::InterfaceInfo> usb::ListInterfaces(bool appendTraceLog)
    {
        TraceLog traceLog(appendTraceLog);
        std::ostream& trace = traceLog.stream;
        std::unique_ptr<usb::Backend> backend = usb::CreateBackend(trace);

        WriteTraceBanner(trace, std::string("EPSON USB INTERFACE SURVEY (") + backend->PlatformName() + ")");

        return SurveyInterfaces(*backend, trace);
    }

    DeviceIdQueryResult usb::QueryDeviceId(int interfaceCandidate, bool appendTraceLog)
    {
        TraceLog traceLog(appendTraceLog);
        std::unique_ptr<usb::Backend> backend = usb::CreateBackend(traceLog.stream);
        return usb::QueryDeviceId(*backend, traceLog.stream, interfaceCandidate);
    }

    DeviceIdQueryResult usb::QueryDeviceId(usb::Backend& backend, std::ostream& trace, int interfaceCandidate)
    {
        DeviceIdQueryResult out;

        WriteTraceBanner(trace, std::string("EPSON USB INTERFACE SURVEY (") + backend.PlatformName() + ")");

        const std::vector<usb::InterfaceInfo> interfaces = SurveyInterfaces(backend, trace);

        const usb::InterfaceInfo* pinned = nullptr;
        if (interfaceCandidate >= 1 && interfaceCandidate <= static_cast<int>(interfaces.size()))
            pinned = &interfaces[static_cast<std::size_t>(interfaceCandidate) - 1];

        auto take = [&out](const usb::InterfaceInfo& info)
        {
            out.found = true;
            out.deviceId = info.deviceId;
            out.device = info.device;
        };

        if (pinned && !pinned->deviceId.empty())
        {
            take(*pinned);
        }
        else if (pinned || interfaceCandidate < 1)
        {
            // A vendor-specific interface cannot name its printer, but the
            // printer-class one of the same device can.
            std::vector<usb::Candidate> products;
            for (const usb::InterfaceInfo& info : interfaces)
            {
                usb::Candidate cand;
                cand.pid = info.device.pid;
                cand.device = info.device.id;
                products.push_back(cand);
            }

            for (const usb::InterfaceInfo& info : interfaces)
            {
                if (info.deviceId.empty())
                    continue;
                if (pinned && !SamePrinter(pinned->device, info.device, CountOfProduct(products, info.device.pid) > 1))
                    continue;

                take(info);
                break;
            }
        }

        if (!out.found)
            trace << "[i] No interface answered the IEEE 1284 device ID query.\n";

        return out;
    }

    void usb::AppendTraceNote(const std::string& text, bool appendTraceLog)
    {
        TraceLog traceLog(appendTraceLog);
        traceLog.stream << text;
    }

    bool usb::ReportSilentPortQueues(const SilentPortQueues& note)
    {
        bool reported = false;

        for (const PrintQueue& queue : note.queues)
        {
            if (queue.waitingJobs <= 0)
                continue;

            reported = true;
            const bool one = (queue.waitingJobs == 1);
            log::Log(log::Level::Warning, log::Stage::Handshake, "usb.print_jobs_waiting",
                     "[!] The printer did not answer, and " + std::to_string(queue.waitingJobs)
                         + (one ? " print job is" : " print jobs are") + " waiting for it in the queue\n"
                         "    \"" + queue.name + "\" on " + note.port + ". A waiting job can keep the printer from\n"
                         "    taking EWR's data. Cancel " + (one ? "it" : "them") + " in Settings > Bluetooth & devices >\n"
                         "    Printers & scanners > the printer > Open print queue, then power-cycle the\n"
                         "    printer - it keeps the part it already received - and run EWR again.",
                     { { "queue", queue.name }, { "port", note.port }, { "jobs", std::to_string(queue.waitingJobs) } });
        }

        for (const PrintQueue& queue : note.queues)
        {
            if (!usb::IsReadyPrintDriver(queue.driver))
                continue;

            reported = true;
            log::Log(log::Level::Warning, log::Stage::Handshake, "usb.ready_print_driver",
                     "[!] The printer did not answer, and Windows Ready Print is driving it: the print\n"
                     "    queue \"" + queue.name + "\" on " + note.port + " uses the Microsoft IPP Class Driver,\n"
                     "    which can keep a printer from answering EWR. Remove the printer in Settings >\n"
                     "    Bluetooth & devices > Printers & scanners, install Epson's own driver for it,\n"
                     "    then run EWR again.",
                     { { "queue", queue.name }, { "port", note.port } });
        }

        return reported;
    }

} // namespace ewr
