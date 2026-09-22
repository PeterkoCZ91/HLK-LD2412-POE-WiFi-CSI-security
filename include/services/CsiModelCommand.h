#ifndef CSI_MODEL_COMMAND_H
#define CSI_MODEL_COMMAND_H

#include <atomic>
#include <stdint.h>
#include "services/CsiModelManager.h"

enum class CsiModelCommand : uint8_t {
    APPLY,
    ROLLBACK,
    CLEAR_CANDIDATE,
    CLEAR_ALL,
    IMPORT   // land a web-imported model as candidate — routed here so the _cand
             // write is serialized on csi_proc with APPLY (no async_tcp race)
};

enum class CsiModelRequestStatus : uint8_t {
    COMPLETED,
    BUSY,
    TIMED_OUT
};

enum class CsiModelCommandState : uint8_t {
    IDLE,
    CLAIMED,
    PENDING,
    EXECUTING,
    ABANDONED_EXECUTING,  // F-03 self-audit fix: worker still running, but the
                          // waiter already timed out — nobody will ever poll()
                          // this slot back to IDLE, so complete() must do it
                          // directly instead of parking in DONE.
    DONE
};

// One bounded web->worker command slot. Only one destructive model transition
// may be in flight; a timed-out waiter either cancels a pending command or marks
// an executing command abandoned so the worker releases the slot on completion.
//
// F-03 self-audit fix (2026-09-22): ownership and abandonment used to be two
// independent atomics (_state + a separate _abandoned bool). complete() read
// _abandoned and only afterward stored the new _state — two separate atomic
// operations, not one transaction. If abandon() ran in the gap between them
// (worker still EXECUTING, so abandon()'s own PENDING->IDLE CAS failed; its
// one poll() attempt also failed because _state hadn't reached DONE yet), the
// caller gave up and returned TIMED_OUT, complete() then stored DONE anyway,
// and nobody was ever going to poll() again — the slot stayed DONE forever,
// wedging every future submit() (which only accepts IDLE). Root cause: state
// and abandonment must be ONE atomic fact, not two that can be observed out
// of order. Fixed by folding abandonment into the state machine itself via a
// dedicated ABANDONED_EXECUTING state — every transition is now a single CAS.
class CsiModelCommandSlot {
public:
    bool submit(CsiModelCommand command, bool force) {
        CsiModelCommandState expected = CsiModelCommandState::IDLE;
        if (!_state.compare_exchange_strong(expected, CsiModelCommandState::CLAIMED,
                                            std::memory_order_acq_rel)) {
            return false;
        }
        _command = command;
        _force = force;
        _state.store(CsiModelCommandState::PENDING, std::memory_order_release);
        return true;
    }

    // IMPORT variant: carries the model payload. _payload is written before the
    // release store on _state, so the claimer's acquire sees a consistent copy.
    bool submit(CsiModelCommand command, bool force, const CsiSiteModel& payload) {
        CsiModelCommandState expected = CsiModelCommandState::IDLE;
        if (!_state.compare_exchange_strong(expected, CsiModelCommandState::CLAIMED,
                                            std::memory_order_acq_rel)) {
            return false;
        }
        _command = command;
        _force = force;
        _payload = payload;
        _state.store(CsiModelCommandState::PENDING, std::memory_order_release);
        return true;
    }

    // Valid only for the worker between claim() and complete().
    const CsiSiteModel& payload() const { return _payload; }

    bool claim(CsiModelCommand& command, bool& force) {
        CsiModelCommandState expected = CsiModelCommandState::PENDING;
        if (!_state.compare_exchange_strong(expected, CsiModelCommandState::EXECUTING,
                                            std::memory_order_acq_rel)) {
            return false;
        }
        command = _command;
        force = _force;
        return true;
    }

    // Worker-side completion. CAS covers both the normal case (a waiter may
    // still poll — go to DONE) and the abandoned case (no waiter will ever
    // poll — release straight back to IDLE) as one atomic transition each;
    // there is no window where the two facts (done vs. abandoned) can be
    // observed inconsistently by another task.
    void complete(CsiModelOp result) {
        _result = result;
        CsiModelCommandState expected = CsiModelCommandState::EXECUTING;
        if (_state.compare_exchange_strong(expected, CsiModelCommandState::DONE,
                                           std::memory_order_acq_rel)) {
            return;
        }
        expected = CsiModelCommandState::ABANDONED_EXECUTING;
        _state.compare_exchange_strong(expected, CsiModelCommandState::IDLE,
                                       std::memory_order_acq_rel);
    }

    bool poll(CsiModelOp& result) {
        CsiModelCommandState expected = CsiModelCommandState::DONE;
        if (!_state.compare_exchange_strong(expected, CsiModelCommandState::CLAIMED,
                                            std::memory_order_acq_rel)) {
            return false;
        }
        result = _result;
        _state.store(CsiModelCommandState::IDLE, std::memory_order_release);
        return true;
    }

    // Try to cancel before the worker claims it (PENDING->IDLE); if the worker
    // already claimed it (EXECUTING), mark it so complete() releases straight
    // to IDLE instead of parking in DONE with no one left to poll it.
    void abandon() {
        CsiModelCommandState expected = CsiModelCommandState::PENDING;
        if (_state.compare_exchange_strong(expected, CsiModelCommandState::IDLE,
                                           std::memory_order_acq_rel)) {
            return;
        }
        expected = CsiModelCommandState::EXECUTING;
        _state.compare_exchange_strong(expected, CsiModelCommandState::ABANDONED_EXECUTING,
                                       std::memory_order_acq_rel);
    }

    CsiModelCommandState state() const {
        return _state.load(std::memory_order_acquire);
    }

private:
    std::atomic<CsiModelCommandState> _state{CsiModelCommandState::IDLE};
    CsiModelCommand _command = CsiModelCommand::APPLY;
    bool _force = false;
    CsiModelOp _result = CsiModelOp::STORE_FAILED;
    CsiSiteModel _payload;   // IMPORT payload; written under the state release/acquire fence
};

#endif
