// SPDX-License-Identifier: GPL-2.0
#pragma once

#include <AcquisitionHandle.h>
#include <QCoreApplication>
#include <QScopeGuard>
#include <QSemaphore>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string_view>
#include <vector>

namespace {
constexpr int DmaFd = 30001;
constexpr int ControlFd = 30002;
constexpr quint32 AdcReady = CDL5_CTRL_ADC_AC_READY | CDL5_CTRL_JESD_READY;
cdl5_ctrl_status boardState{};
std::mutex registers;
std::mutex dma;
cdl5_ctrl_capture_config applying{};
std::atomic<bool> armed{false}, triggered{false}, framePending{false}, workerInDma{false};
QByteArray source;
qsizetype position = 0;
std::atomic<int> starts{0}, stops{0}, resets{0}, reads{0}, waits{0}, softResets{0}, adcCommands{0};
std::atomic<int> busyStarts{0}, dmaCloses{0};
std::atomic<int> idleWaits{0};
std::atomic<std::chrono::steady_clock::duration::rep> firstIdleAt{0}, secondIdleAt{0};
std::atomic<int> openQueries{0}, ownerQueries{0}, captureConfigs{0}, startsWithPendingConfig{0};
enum class Fault { None, DeferredConfig, NoFrame, IdleAfterFrame, SetAdc, SetConfig, Stop, Start, Trigger, Wait, Read, ShortTransfer };
std::atomic<Fault> fault{Fault::None};
enum class DmaCall { None, Wait, WaitReturn, Read };
std::atomic<DmaCall> pauseAt{DmaCall::None};
QSemaphore connected, delivered, dmaEntered, releaseDmaCall, stopIssued, idlePolled;
std::vector<QByteArray> chunks;
std::atomic<int> logs{0};

void check(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "FAIL " << message << '\n';
        std::abort();
    }
}

bool onOwnerThread()
{
    return QThread::currentThread() == QCoreApplication::instance()->thread();
}

bool pauseWorker(DmaCall call)
{
    if (!pauseAt.compare_exchange_strong(call, DmaCall::None)) return false;
    dmaEntered.release();
    check(releaseDmaCall.tryAcquire(1, 3000), "test released the blocked DMA call");
    return true;
}

void prepare()
{
    source = QByteArray((Cdl5::Rows * Cdl5::Columns + 1) * Cdl5::RecordBytes, Qt::Uninitialized);
    for (qsizetype i = 0; i < source.size(); ++i)
        source[i] = char(i % 251);
    boardState = {};
    boardState.geometry = (quint32(Cdl5::Profile) << 28) | (quint32(Cdl5::Lanes) << 24)
        | (quint32(Cdl5::Rows) << 8) | Cdl5::Columns;
    boardState.active_mask = (1u << Cdl5::Channels) - 1;
    boardState.frame_words = static_cast<quint32>(source.size() / 4);
    boardState.flags = CDL5_CTRL_STOPPED | AdcReady;
    boardState.capture = {
        .trigger_period = 250000000u / Cdl5::RateHz,
        .accum_count = 0,
        .bin_start = 40,
        .power_shift = 7,
        .channel_map = 0x1fa,
        .range_mode = 1,
    };
    applying = {};
    armed = triggered = framePending = workerInDma = false;
    starts = stops = resets = reads = waits = softResets = adcCommands = logs = 0;
    busyStarts = dmaCloses = 0;
    idleWaits = 0;
    firstIdleAt = secondIdleAt = 0;
    openQueries = ownerQueries = captureConfigs = startsWithPendingConfig = 0;
    chunks.clear();
    fault = Fault::None;
    pauseAt = DmaCall::None;
    for (auto *semaphore : {&connected, &delivered, &dmaEntered, &releaseDmaCall, &stopIssued, &idlePolled})
        while (semaphore->tryAcquire()) {}
}

void completeConfig()
{
    if (applying.accum_count == 0) return;
    boardState.capture = applying;
    applying = {};
}

void query(cdl5_ctrl_status &out)
{
    const std::lock_guard lock(registers);
    check(!armed || onOwnerThread(), "only the owner queries control during capture");
    if (onOwnerThread()) {
        ++ownerQueries;
    } else {
        ++openQueries;
    }
    out = boardState;
}

int command(const cdl5_ctrl_command &cmd)
{
    const std::lock_guard lock(registers);
    switch (cmd.operation) {
    case CDL5_CTRL_SET_ADC_AC:
        check(!onOwnerThread() && (boardState.flags & (CDL5_CTRL_ADC_AC_READY | CDL5_CTRL_ADC_BUSY)) == 0,
              "request AC during open while ADC is idle and AC is inactive");
        ++adcCommands;
        if (fault == Fault::SetAdc) { errno = EIO; return -1; }
        break;
    case CDL5_CTRL_SET_CAPTURE_CONFIG: {
        const auto &config = cmd.capture;
        const auto &active = boardState.capture;
        check(onOwnerThread() && !armed, "owner configures capture before DMA START");
        check(config.trigger_period == active.trigger_period &&
              config.power_shift == active.power_shift &&
              config.channel_map == active.channel_map &&
              config.range_mode == active.range_mode,
              "SET carries every preserved field from the preflight query");
        if (fault == Fault::SetConfig) { errno = EBUSY; return -1; }
        ++captureConfigs;
        applying = config;
        break;
    }
    case CDL5_CTRL_TRIGGER_SINGLE:
        check(onOwnerThread(), "owner triggers FPGA");
        check(armed, "DMA armed before trigger");
        if (fault == Fault::Trigger) { errno = EIO; return -1; }
        triggered = true;
        framePending = true;
        boardState.flags &= ~CDL5_CTRL_STOPPED;
        break;
    case CDL5_CTRL_STOP:
        check(onOwnerThread(), "owner stops FPGA");
        if (fault == Fault::Stop) { errno = EIO; return -1; }
        triggered = false; // STOP prevents another trigger while the current frame drains.
        if (!framePending) boardState.flags |= CDL5_CTRL_STOPPED;
        ++stops;
        stopIssued.release();
        break;
    case CDL5_CTRL_SOFT_RESET:
        check(onOwnerThread(), "owner recovers FPGA");
        check(!armed && !triggered, "FPGA soft reset follows STOP and any necessary DMA RESET");
        ++softResets;
        applying = {};
        framePending = false;
        boardState.flags |= CDL5_CTRL_STOPPED;
        break;
    default:
        check(false, "unexpected control operation");
    }
    return 0;
}

}

extern "C" int __real_open64(const char *, int, ...);
extern "C" int __real_close(int);
extern "C" int __real_ioctl(int, unsigned long, ...);
extern "C" ssize_t __real_read(int, void *, size_t);
extern "C" off64_t __real_lseek64(int, off64_t, int);

extern "C" int __wrap_open64(const char *path, int flags, ...)
{
    if (std::string_view(path) == "/fake/dma") {
        check((flags & O_ACCMODE) == O_RDONLY, "read-only DMA");
        return DmaFd;
    }
    if (std::string_view(path) == "/fake/ctrl") {
        check((flags & O_ACCMODE) == O_RDWR, "read-write control");
        return ControlFd;
    }
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = static_cast<mode_t>(va_arg(args, int));
        va_end(args);
    }
    return __real_open64(path, flags, mode);
}

extern "C" int __wrap_close(int fd)
{
    if (fd == DmaFd) {
        const std::lock_guard lock(dma);
        armed = false;
        ++dmaCloses;
        return 0;
    }
    return fd == ControlFd ? 0 : __real_close(fd);
}

extern "C" int __wrap_ioctl(int fd, unsigned long request, ...)
{
    va_list args;
    va_start(args, request);
    if (fd == ControlFd) {
        int result = 0;
        if (request == CDL5_CTRL_COMMAND) {
            result = command(*va_arg(args, const cdl5_ctrl_command *));
        } else {
            check(request == CDL5_CTRL_QUERY, "known control ioctl");
            query(*va_arg(args, cdl5_ctrl_status *));
        }
        va_end(args);
        return result;
    }
    if (fd != DmaFd) {
        void *arg = va_arg(args, void *);
        va_end(args);
        return __real_ioctl(fd, request, arg);
    }
    if (request == CDL5_DMA_CAPS || request == CDL5_DMA_CAPACITY) {
        *va_arg(args, __u32 *) = request == CDL5_DMA_CAPS ? 1 : 4 * 1024 * 1024;
        va_end(args);
        return 0;
    }
    if (request == CDL5_DMA_RESET) {
        va_end(args);
        const std::lock_guard lock(dma);
        check(onOwnerThread(), "owner resets DMA");
        armed = false;
        ++resets;
        return 0;
    }
    auto *dmaRequest = va_arg(args, cdl5_dma_ioc *);
    va_end(args);
    if (request == CDL5_DMA_START) {
        check(onOwnerThread(), "owner starts DMA");
        const std::lock_guard dmaLock(dma);
        if (armed) { ++busyStarts; errno = EBUSY; return -1; }
        const std::lock_guard lock(registers);
        check(!triggered && (boardState.flags & CDL5_CTRL_STOPPED), "FPGA idle before DMA START");
        check(dmaRequest->length == static_cast<quint32>(source.size()), "frame length from FPGA");
        if (applying.accum_count != 0) ++startsWithPendingConfig;
        ++starts;
        position = 0;
        waits = 0;
        if (fault == Fault::Start) { errno = EIO; return -1; }
        armed = true;
        if (fault != Fault::DeferredConfig) completeConfig();
        return 0;
    }
    check(!onOwnerThread(), "worker waits for DMA");
    check(request == CDL5_DMA_WAIT_KEEP, "worker uses WAIT_KEEP");
    check(dmaRequest->timeout_ms == 100, "bounded driver waits");
    std::unique_lock dmaLock(dma);
    if (!armed) {
        if (fault == Fault::IdleAfterFrame && reads > 0) {
            fault = Fault::None;
            errno = EIO;
            return -1;
        }
        const int call = idleWaits.fetch_add(1);
        if (call == 0) firstIdleAt = std::chrono::steady_clock::now().time_since_epoch().count();
        if (call == 1) secondIdleAt = std::chrono::steady_clock::now().time_since_epoch().count();
        if (call < 8) idlePolled.release();
        errno = EINVAL;
        return -1;
    }
    if (!framePending) { errno = EAGAIN; return -1; }
    check(!workerInDma.exchange(true), "one receive syscall at a time");
    const auto leave = qScopeGuard([] { workerInDma = false; });
    ++waits;
    if (pauseWorker(DmaCall::Wait)) { errno = EAGAIN; return -1; }
    if (fault == Fault::Wait) { errno = EIO; return -1; }
    if (fault == Fault::NoFrame) { errno = EAGAIN; return -1; }
    dmaRequest->status = 0;
    dmaRequest->length = dmaRequest->transferred = static_cast<quint32>(source.size());
    {
        const std::lock_guard lock(registers);
        armed = false;
        framePending = false;
        if (!triggered) boardState.flags |= CDL5_CTRL_STOPPED;
    }
    if (fault == Fault::ShortTransfer)
        dmaRequest->transferred -= Cdl5::RecordBytes;
    dmaLock.unlock();
    pauseWorker(DmaCall::WaitReturn); // The kernel released the buffer, but the ioctl has not returned.
    return 0;
}

extern "C" off64_t __wrap_lseek64(int fd, off64_t offset, int whence)
{
    if (fd != DmaFd) return __real_lseek64(fd, offset, whence);
    check(!onOwnerThread(), "worker rewinds DMA");
    check(offset == 0 && whence == SEEK_SET, "read offset reset per frame");
    position = 0;
    return 0;
}

extern "C" ssize_t __wrap_read(int fd, void *data, size_t size)
{
    if (fd != DmaFd) return __real_read(fd, data, size);
    check(!onOwnerThread(), "worker reads DMA");
    check(!workerInDma.exchange(true), "one receive syscall at a time");
    const auto leave = qScopeGuard([] { workerInDma = false; });
    pauseWorker(DmaCall::Read);
    const std::lock_guard lock(dma);
    if (armed) { errno = EBUSY; return -1; }
    if (fault == Fault::Read) { errno = EIO; return -1; }
    if (reads.fetch_add(1) == 0) { errno = EINTR; return -1; }
    const auto n = std::min<qsizetype>({static_cast<qsizetype>(size), 137, source.size() - position});
    memcpy(data, source.constData() + position, static_cast<size_t>(n));
    position += n;
    return n;
}
