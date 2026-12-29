#pragma once
#include "ewr/backup.h"
#include "ewr/gateway.h"
#include "ewr/database.h"
#include "ewr/gates.h"
#include "ewr/log.h"
#include "ewr/restore.h"
#include "ewr/run_lock.h"
#include "ewr/status.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ewr {

    // ------------------------------------------------------------------
    //  Snapshots and outcomes (structured data for any host to render)
    // ------------------------------------------------------------------

    enum class ResetPhase
    {
        NotStarted,     // nothing was attempted: the preflight a flow requires did not answer
        Aborted,        // a blocker was declined - nothing was written
        DeviceNotFound, // no Epson interface answered at write time
        WriteFailed,    // the write session ran and did not succeed
        Done,           // the reset writes were acknowledged
        NotSupported,   // EWR cannot reset this model, or not this way to the printer - nothing was written
    };

    // A gate that objected and was told to go ahead: by --force-yes, a typed
    // yes or a host callback. A caller reading only the result has to be able
    // to see that the run wrote past an objection.
    struct GateOverride
    {
        std::string gate;   // "model_mismatch", "blocker" or "db_conflict"
        std::string detail; // the model the printer reported, or the blocker's name
        int errorCode = -1; // the printer's ST2 error code, for a printer error
    };

    struct ResetOutcome
    {
        ResetPhase phase = ResetPhase::NotStarted;

        // The writes were acknowledged and nothing read back disagreed. A
        // read-back mismatch leaves phase Done and this false.
        bool success = false;
        // What the write session acknowledged. Both stay 0 when it never ran.
        size_t writesVerified = 0;
        size_t writesTotal = 0;
        // The database's primary keyword was refused, or acknowledged with
        // nothing changed, and 'wkey1' worked - a reportable database fix.
        bool alternateKeyUsed = false;
        // Schema-4 close step: true when it confirmed or none was needed.
        bool committed = true;

        // Read-back verification (runs only when the preflight read worked).
        bool verificationRan = false;
        size_t verifyMismatches = 0; // counters differing from their reset value
        size_t verifyUnread = 0;     // counters that did not answer the read-back
        // Of the mismatches, those still holding their preflight value: the
        // write was acknowledged and dropped.
        size_t verifyUnchanged = 0;

        StateSnapshot before; // preflight snapshot
        StateSnapshot after;  // read-back snapshot

        // In the order they were passed. The model check lives in the host,
        // so the host puts its own entry first.
        std::vector<GateOverride> overrides;

        // The preflight value of every byte the writes overwrite, built once
        // the run is decided. False when there was no preflight to take it
        // from; `backupLocation` is where the host kept it, empty if nowhere.
        bool backupTaken = false;
        Backup backup;
        std::string backupLocation;

        // A restore leaves out the bytes that already held the file's value.
        std::vector<uint16_t> unchanged;

        std::string error; // failure detail when the run did not complete
    };

    // ------------------------------------------------------------------
    //  Session: the whole reset lifecycle behind one API
    // ------------------------------------------------------------------

    // Host hooks for the moments a reset needs its host. All optional; an
    // empty struct is a fully unattended reset that aborts on any blocker.
    struct ResetHandlers
    {
        std::function<void(const StateSnapshot&)> onPreflight;
        DecisionCallback onBlocker;
        // The unconditional ask-once gate, after every other gate and right
        // before the first EEPROM write. False aborts with nothing written;
        // unset means proceed, so unattended hosts keep their behavior.
        std::function<bool(const StateSnapshot&)> confirmWrite;
        // After confirmWrite and before the first write, with every byte the
        // writes overwrite as the preflight read it. False means the backup
        // could not be kept, which gates the run like a printer error does;
        // `location` is where it went. Unset: the backup is still built and
        // returned in the outcome, but nothing is gated on keeping it.
        std::function<bool(const Backup&, std::string& location)> saveBackup;
        std::function<void(const StateSnapshot&)> onVerify;
    };

    // The reset lifecycle over one database model: preflight read, blocker
    // policy, EEPROM writes, schema-4 commit, read-back verification.
    // Progress flows through log.h events, decisions through ResetHandlers.
    class Session
    {
    public:
        // `model` and `gateway` must outlive the session.
        Session(const DbPrinterModel& model,
                IDeviceGateway& gateway,
                log::Reporter& reporter = log::Default(),
                ExecutorOptions queryOptions = ExecutorOptions::ForQueries());
        // A temporary would be gone before the first read.
        Session(const DbPrinterModel&& model, IDeviceGateway& gateway) = delete;
        Session(const DbPrinterModel&& model, IDeviceGateway& gateway, log::Reporter& reporter) = delete;
        Session(const DbPrinterModel&& model, IDeviceGateway& gateway, log::Reporter& reporter,
                ExecutorOptions queryOptions) = delete;

        StateSnapshot ReadState() const;

        // Reads an explicit address list with the model's read key. Backs
        // the --dump diagnostic. A long list is read with range reads (0x51)
        // once the printer has shown, on a probe of the first bytes, that it
        // answers them exactly as it answers single reads; any other answer
        // means single reads for the rest of this session. The reset itself
        // never reads this way: its lifecycle keeps the single reads every
        // verified reset was done with.
        StateSnapshot ReadAddresses(const std::vector<uint16_t>& addresses) const;

        // Whether range reads were found to work. Unknown until a long enough
        // ReadAddresses call has probed.
        enum class RangeReads { Unknown, Work, Refused };
        RangeReads RangeReadSupport() const { return m_rangeReads; }

        ResetOutcome Reset(const ResetHandlers& handlers = {});

        // Same lifecycle over ink_groups, with two differences: INK OUT does
        // not gate it, and there is no commit step. On chipped cartridges the
        // chip is authoritative, so the reset will not hold.
        ResetOutcome ResetInk(const ResetHandlers& handlers = {});

        // Writes back what restore::Plan kept of a backup or a dump, through the
        // same lifecycle: preflight (required), gates, backup of what it
        // overwrites, writes, commit, read-back against the file's values.
        // Only bytes that differ are written, and a file that names another
        // serial than the printer reports is a gate of its own.
        ResetOutcome Restore(const RestorePlan& plan, const ResetHandlers& handlers = {});

    private:
        // Everything that differs between the waste-pad and ink resets, so
        // RunLifecycle() stays the single hardware-verified write path.
        struct ResetFlow
        {
            std::vector<std::vector<unsigned char>> sequence;
            // Every address `sequence` writes, for the backup.
            std::vector<uint16_t> writeAddresses;
            // Backup::target.
            std::string target;
            // nullopt = the model's own counter bytes (the waste default).
            std::optional<std::vector<uint16_t>> readAddresses;
            // Parallel vectors: what the read-back must show.
            std::vector<uint16_t> verifyAddresses;
            std::vector<uint8_t> verifyValues;
            std::function<std::optional<Blocker>(const PrinterStatus&)> classify;
            // Appended to "The printer reports <ERROR>" for expected errors.
            std::string expectedErrorNote;
            // Noun for the verification verdicts ("counter", "ink counter").
            std::string counterNoun = "counter";
            // What the read-back compares against, in those verdicts.
            std::string expectedValueNoun = "reset value";
            // What the run is called in its progress lines.
            std::string runNoun = "reset";
            // The read-only re-check to suggest on a verify mismatch.
            std::string recheckCommand = "'ewr --status'";
            // Schema-4 close step after the writes (waste only).
            bool commit = false;
            // Abort when the preflight cannot be read: ink never runs blind.
            bool requirePreflight = false;
            // After the printer's own gate, with the preflight reading: may
            // narrow the writes to what that reading says is needed and ask a
            // gate of its own. False stops the run with `out` as it left it.
            std::function<bool(const StateSnapshot& before, ResetFlow& flow, ResetOutcome& out,
                               const ResetHandlers& handlers)> afterPreflight;
        };

        ResetOutcome RunLifecycle(ResetFlow flow, const ResetHandlers& handlers);

        // False when the run must stop: a backup that could not be kept, or
        // came back short, and the host declined to go on without it.
        bool KeepBackup(const ResetFlow& flow, const ResetHandlers& handlers, ResetOutcome& out);

        // Reads the written bytes back and sets out's verify* counts afresh.
        void VerifyReadBack(const ResetFlow& flow, const ResetHandlers& handlers, ResetOutcome& out);

        // Bytes the `first` read-back found unwritten and the `second` never read.
        static size_t CountUnconfirmed(const ResetFlow& flow, const StateSnapshot& first, const StateSnapshot& second);

        StateSnapshot ReadStateFor(const std::vector<uint16_t>* addressOverride) const;

        // One query session of range reads, one per (start, count) chunk.
        // `values` gets every byte that parsed; a chunk that did not is left
        // out, for the caller to read byte by byte.
        StateSnapshot ReadRanges(const std::vector<std::pair<uint16_t, uint8_t>>& chunks,
                                 std::vector<bool>& parsed) const;
        // The status still comes over D4; the counters only answer in JIG mode.
        StateSnapshot ReadJigStateFor(const std::vector<uint16_t>* addressOverride) const;
        ExecutorOptions BuildWriteOptions() const;
        std::vector<std::vector<unsigned char>> BuildWriteSession(
            const std::vector<std::pair<uint16_t, uint8_t>>& writes) const;
        bool RunCommit(const ExecutorOptions& writeOptions);

        const DbPrinterModel& m_model;
        IDeviceGateway& m_gateway;
        log::Reporter& m_reporter;
        ExecutorOptions m_queryOptions;
        mutable RangeReads m_rangeReads = RangeReads::Unknown;
    };

} // namespace ewr
