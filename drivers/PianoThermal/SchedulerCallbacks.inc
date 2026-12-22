// SPDX-License-Identifier: BSD-2-Clause-Patent
// The thread-load snapshots advance only on real context switches.
schedutil::Tracker tracker;
// Shared by scheduler callbacks and the thermal work loop.
struct SchedState {
    scmi::Domain domains[2]{};
    scmi::FastChannel fcSet[2]{};
    int8_t coreDomain[schedutil::Tracker::kCores]{};
    uint64_t domainMask[2]{};
    uint32_t maxKhz[2]{};
    uint32_t curKhz[2]{};
    schedutil::SchedutilDomain sched[2]{};
    IOSimpleLock *fcLock[2]{};
    uint64_t levelChanges[2]{};
    uint64_t cswUpdates[2]{};
    uint32_t callbackState = 0;  // bit 0 admits callbacks, the upper bits count users
    uint32_t fastSwitchReady = 0;
    uint32_t fastSwitchSuspended = 0;
    uint32_t schedutilEnabled = 1;
    uint64_t inputBoostDurationAbs = 0;
    uint32_t inputBoostFloorKhz[2]{schedutil::kInputBoostFloorPerfKhz, schedutil::kInputBoostFloorPrimeKhz};
} schedState;
// Admission and counting share one atomic operation so stop cannot see zero
// between an entrant observing the open gate and acquiring its reference.
constexpr uint32_t kOpen = 1, kUser = 2;
struct CallbackScope {
    const bool admitted = (__atomic_fetch_add(&schedState.callbackState, kUser, __ATOMIC_ACQUIRE) & kOpen) != 0;
    ~CallbackScope() { __atomic_fetch_sub(&schedState.callbackState, kUser, __ATOMIC_RELEASE); }
    bool accepts(uint64_t timestamp) const {
        // XNU samples the event before it loads the function pointer. A saved
        // pointer invoked after restart still carries the previous run's time.
        return admitted && timestamp > tracker.base;
    }
};
// Serialises a domain's fast-channel writers (Linux sugov_update_shared's update_lock): the scheduler
// callbacks on its cores and the thermal poll.
struct FcGuard {
    IOSimpleLock *lock;
    IOInterruptState state;
    explicit FcGuard(IOSimpleLock *l) : lock(l), state(IOSimpleLockLockDisableInterrupt(l)) {}
    ~FcGuard() { IOSimpleLockUnlockEnableInterrupt(lock, state); }
    FcGuard(const FcGuard &) = delete;
    FcGuard &operator=(const FcGuard &) = delete;
};
// The scheduler keeps 64 bytes per thread for the controller (osfmk/arm/thread.h perfcontrol_state).
static_assert(sizeof(schedutil::ThreadLoad) <= 64, "perfcontrol state");
schedutil::ThreadLoad *threadLoad(struct perfcontrol_thread_data *thread) {
    if (!thread || thread->perfctl_class == PERFCONTROL_CLASS_IDLE || !thread->perfctl_state) return nullptr;
    auto *slot = static_cast<schedutil::ThreadLoad *>(thread->perfctl_state);
    if (thread->perfctl_class == PERFCONTROL_CLASS_UTILITY ||
        thread->perfctl_class == PERFCONTROL_CLASS_BACKGROUND) {
        slot->flags |= schedutil::kThreadFlagBackground;
    } else {
        slot->flags &= ~schedutil::kThreadFlagBackground;
    }
    return slot;
}
void updateFrequency(perfcontrol_event event, uint32_t cpu, uint64_t timestamp,
                     schedutil::ThreadLoad *off, schedutil::ThreadLoad *on) {
    const int8_t d = cpu < schedutil::Tracker::kCores ? schedState.coreDomain[cpu] : -1;
    const uint32_t curKhz = d >= 0 ? __atomic_load_n(&schedState.curKhz[d], __ATOMIC_RELAXED) : 0;
    const uint32_t maxKhz = d >= 0 ? schedState.maxKhz[d] : 0;
    const bool quantum = event == QUANTUM_EXPIRY;
    // A quantum continues the same run. liveKhz() projects it from the last real switch.
    if (!quantum) tracker.contextSwitch(cpu, timestamp, off, on, curKhz, maxKhz);
    if (d < 0 || !schedState.domains[d].count ||
        !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&schedState.fastSwitchSuspended, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&schedState.schedutilEnabled, __ATOMIC_ACQUIRE)) return;
    auto &ds = schedState.sched[d];
    const uint64_t absNow = mach_absolute_time();
    if (!ds.shouldUpdate(absNow, true)) return;
    const unsigned activeCores = !quantum ? tracker.domainActiveCount(schedState.domainMask[d]) : 1u;
    const bool domainIdle = !quantum && on == nullptr && activeCores == 0u;
    const uint32_t capIdx = __atomic_load_n(&ds.maxLevel, __ATOMIC_ACQUIRE);
    const uint32_t thermalCapKhz =
        capIdx < schedState.domains[d].count ? schedState.domains[d].levels[capIdx].khz : maxKhz;
    const uint32_t iFloorCap = __atomic_load_n(&ds.interactiveFloorKhz, __ATOMIC_ACQUIRE);
    const uint32_t inFloor = __atomic_load_n(&schedState.inputBoostFloorKhz[d], __ATOMIC_RELAXED);
    const uint32_t reqKhz = domainIdle
        ? 0u
        : tracker.domainDemandKhz(schedState.domainMask[d], timestamp, curKhz, maxKhz, thermalCapKhz, iFloorCap, inFloor);
    unsigned target = reqKhz ? scmi::slowestAtLeast(schedState.domains[d], reqKhz) : 0u;
    if (d == 0 && !quantum) {
        const uint32_t mtFloor = __atomic_load_n(&ds.mtFloorLevel, __ATOMIC_ACQUIRE);
        if (mtFloor && __atomic_load_n(&ds.mtFloorThermalOk, __ATOMIC_ACQUIRE) &&
            activeCores >= 3u && target < mtFloor) {
            target = mtFloor;
        }
    }
    const uint32_t curTarget = __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED);
    if (!quantum) {
        const uint32_t idleNow = tracker.idleCount(cpu);
        if (target < curTarget) {
            if (domainIdle) {
                __atomic_store_n(&ds.savedIdle[cpu], idleNow, __ATOMIC_RELAXED);
            } else if (ds.shouldHoldDown(curTarget, absNow) || ds.holdFreq(cpu, idleNow)) {
                target = curTarget;
            }
        } else {
            __atomic_store_n(&ds.savedIdle[cpu], idleNow, __ATOMIC_RELAXED);
            const uint32_t hFloor = __atomic_load_n(&ds.highFloorLevel, __ATOMIC_ACQUIRE);
            if (__atomic_load_n(&ds.downHoldAbs, __ATOMIC_ACQUIRE) && hFloor && target >= hFloor)
                __atomic_store_n(&ds.highSinceAbs, absNow, __ATOMIC_RELEASE);
        }
    }
    target = ds.clampLevel(target);
    const bool rising = target > curTarget;
    if (target == curTarget || (quantum && !rising) || !ds.shouldUpdate(absNow, rising || domainIdle)) return;
    auto commit = [&] {
        if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
            !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&schedState.fastSwitchSuspended, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&schedState.schedutilEnabled, __ATOMIC_ACQUIRE) ||
            !schedState.fcSet[d].ready()) return;
        const auto request = quantum ? schedutil::FastRequest::RiseOnly
                           : (domainIdle ? schedutil::FastRequest::IdleDrop : schedutil::FastRequest::Demand);
        const int appliedTarget = ds.commitFast(schedState.fcSet[d], schedState.domains[d], target,
                                                mach_absolute_time, request);
        if (appliedTarget >= 0) {
            __atomic_store_n(&schedState.curKhz[d], schedState.domains[d].levels[appliedTarget].khz, __ATOMIC_RELEASE);
            __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
            if (!quantum) __atomic_fetch_add(&schedState.cswUpdates[d], 1u, __ATOMIC_RELAXED);
        }
    };
    if (quantum) {
        // XNU thread_quantum_expire runs at splsched. Never wait on another domain writer here.
        if (!IOSimpleLockTryLock(schedState.fcLock[d])) return;
        commit();
        IOSimpleLockUnlock(schedState.fcLock[d]);
    } else {
        FcGuard guard(schedState.fcLock[d]);
        commit();
    }
}
void contextSwitch(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                   struct perfcontrol_thread_data *offcore, struct perfcontrol_thread_data *oncore,
                   struct perfcontrol_cpu_counters *, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    updateFrequency(event, cpu, timestamp, threadLoad(offcore), threadLoad(oncore));
}
void stateUpdate(perfcontrol_event event, uint32_t cpu, uint64_t timestamp, uint32_t,
                 struct perfcontrol_thread_data *thread, uint64_t *) {
    CallbackScope scope;
    if (!scope.accepts(timestamp)) return;
    if (event == QUANTUM_EXPIRY && threadLoad(thread))
        updateFrequency(event, cpu, timestamp, nullptr, nullptr);
}
struct sched_perfcontrol_callbacks perfCallbacks;

void registerPerfcontrol() {
    perfCallbacks = {};
    perfCallbacks.version = SCHED_PERFCONTROL_CALLBACKS_VERSION_5;
    perfCallbacks.csw = contextSwitch;
    perfCallbacks.state_update = stateUpdate;
    __atomic_fetch_or(&schedState.callbackState, kOpen, __ATOMIC_RELEASE);
    sched_perfcontrol_register_callbacks(&perfCallbacks, sizeof(schedutil::ThreadLoad));
}

void unregisterPerfcontrol() {
    __atomic_fetch_and(&schedState.callbackState, ~kOpen, __ATOMIC_ACQ_REL);
    sched_perfcontrol_register_callbacks(nullptr, 0);
    // XNU dispatches at splsched. Cross the IRQ-masked pointer load and return
    // on CPUs accepting IPIs. A secondary can schedule before its first IPI
    // (kern/startup.c, processor_start_thread), so also drain admitted users.
    cpu_broadcast_xcall_simple(FALSE, [](void *) {}, nullptr);
    while (__atomic_load_n(&schedState.callbackState, __ATOMIC_ACQUIRE) != 0)
        IOSleep(1);
}

// Immediate sub-millisecond fastchannel ramp on HID events: stamp the input-boost window and
// push every domain straight to its OPP-13 floor (clamped by the thermal ceiling), RiseOnly so
// the 500 us up-rate limit still serialises the doorbell writes.
void boostInputNow() {
    const uint64_t dur = __atomic_load_n(&schedState.inputBoostDurationAbs, __ATOMIC_ACQUIRE);
    if (!dur || !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&schedState.fastSwitchSuspended, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&schedState.schedutilEnabled, __ATOMIC_ACQUIRE)) return;
    const uint64_t now = mach_absolute_time();
    tracker.noteInputBoost(now + dur);
    for (unsigned d = 0; d < 2; ++d) {
        const auto &dom = schedState.domains[d];
        const uint32_t floorKhz = __atomic_load_n(&schedState.inputBoostFloorKhz[d], __ATOMIC_RELAXED);
        if (!floorKhz || !dom.count || !schedState.fcSet[d].ready() || !schedState.fcLock[d]) continue;
        auto &ds = schedState.sched[d];
        const unsigned target = ds.clampLevel(scmi::slowestAtLeast(dom, floorKhz));
        if (target <= __atomic_load_n(&ds.nextLevel, __ATOMIC_RELAXED)) continue;
        if (!ds.shouldUpdate(now, true)) continue;
        FcGuard guard(schedState.fcLock[d]);
        if (!(__atomic_load_n(&schedState.callbackState, __ATOMIC_RELAXED) & kOpen) ||
            !__atomic_load_n(&schedState.fastSwitchReady, __ATOMIC_ACQUIRE) ||
            __atomic_load_n(&schedState.fastSwitchSuspended, __ATOMIC_ACQUIRE) ||
            !__atomic_load_n(&schedState.schedutilEnabled, __ATOMIC_ACQUIRE) ||
            !schedState.fcSet[d].ready()) continue;
        const int applied = ds.commitFast(schedState.fcSet[d], dom, target, mach_absolute_time,
                                          schedutil::FastRequest::RiseOnly);
        if (applied >= 0) {
            __atomic_store_n(&schedState.curKhz[d], dom.levels[applied].khz, __ATOMIC_RELEASE);
            __atomic_fetch_add(&schedState.levelChanges[d], 1u, __ATOMIC_RELAXED);
        }
    }
}
