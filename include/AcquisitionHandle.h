// SPDX-License-Identifier: GPL-2.0
#pragma once
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>
#include <sys/ioctl.h>
#include <unistd.h>
#include <QMetaObject>
#include <cdl5-ctrl.h>
#include <cdl5-dma-proxy.h>
#include "DmaHandle.h"
#include "Cdl5Protocol.h"

// The owner thread controls acquisition. The worker waits throughout the
// connection and reads whatever frame the proxy has completed.
class Cdl5DmaHandle : public DmaHandle
{
    Q_OBJECT
public:
    using DmaHandle::DmaHandle;
    static DmaParameters parameters(std::string path = "/dev/cdl5_dma_proxy")
    {
        return {std::move(path)};
    }
Q_SIGNALS:
    void logMessage(const std::string &message) const override;
    void connectionChanged(HandleCore::ResourcePhase connected) override;


protected:
    ~Cdl5DmaHandle() override = default;

private:
    using Clock = std::chrono::steady_clock;
    using FrameSink = std::function<void(std::shared_ptr<DmaConnection>, std::span<const unsigned char>, RxTime)>;
    static constexpr quint32 StartBin = 15;
    static constexpr auto WaitInterval = std::chrono::milliseconds(100);

    enum class Completion
    {
        DmaFinished,
        WaitFailed,
    };
    struct Frame
    {
        quint32 bytes = 0;
        Clock::time_point deadline{};
        std::optional<Completion> completion; // Protected by gate_.
        bool stopSent = false; // Owner thread only, to avoid duplicate register writes.
    };

    static bool hasFlags(const cdl5_ctrl_status &state, quint32 flags) noexcept
    {
        return (state.flags & flags) == flags;
    }
    static cdl5_ctrl_status queryControl(const DmaConnection &conn)
    {
        cdl5_ctrl_status state{};
        systemCheck(::ioctl(conn.controlDescriptor(), CDL5_CTRL_QUERY, &state) == 0, "CDL5 control QUERY");
        return state;
    }
    static void sendControl(const DmaConnection &conn, cdl5_ctrl_operation operation,
                            const char *action, const cdl5_ctrl_capture_config &capture = {})
    {
        const cdl5_ctrl_command command{static_cast<__u32>(operation), capture};
        systemCheck(::ioctl(conn.controlDescriptor(), CDL5_CTRL_COMMAND, &command) == 0, action);
    }
    static void systemCheck(bool success, const char *action)
    {
        if (!success) throw std::system_error(errno, std::generic_category(), action);
    }
    static void require(bool valid, const char *message)
    {
        if (!valid) throw std::runtime_error(message);
    }
    std::shared_ptr<DmaConnection> connOpen(const DmaParameters &params) override
    {
        auto conn = DmaHandle::connOpen(params);
        if (!conn || isInterruptionRequested()) return {};
        try {
            const auto state = queryControl(*conn);
            if ((state.flags & (CDL5_CTRL_ADC_BUSY | CDL5_CTRL_ADC_AC_READY)) == 0) {
                try {
                    require(hasFlags(state, CDL5_CTRL_STOPPED), "CDL5 FPGA must be stopped to initialize ADC");
                    sendControl(*conn, CDL5_CTRL_SET_ADC_AC, "CDL5 control SET_ADC_AC");
                } catch (const std::exception &error) {
                    Q_EMIT logMessage(error.what());
                }
            }
            return isInterruptionRequested() ? nullptr : conn;
        } catch (const std::exception &error) {
            Q_EMIT logMessage(error.what());
            return {};
        }
    }
    void connBreak(std::shared_ptr<DmaConnection> conn) const override
    {
        if (conn && frame_) (void)sendStop(*conn, frame_.get());
        const_cast<Cdl5DmaHandle *>(this)->requestInterruption();
        {
            const std::lock_guard lock(gate_);
            frame_.reset();
        }
        wake_.notify_all();
    }
    bool connSend(std::shared_ptr<DmaConnection> conn, const std::vector<unsigned char> &view) const override
    {
        if (!conn || QThread::currentThread() != thread()) return false;
        const auto bytes = QByteArray::fromRawData(reinterpret_cast<const char *>(view.data()), static_cast<qsizetype>(view.size()));
        const auto request = Cdl5::decodeCommand(bytes);
        if (!request) return false;
        if (*request == 0) return sendStop(*conn, frame_.get());
        return startCapture(*conn, *request);
    }
    RXRuling onRX(std::span<const unsigned char> view, RxTime at, std::shared_ptr<DmaConnection>) override
    {
        return {view, RXRuling::Decode, at};
    }
    TXRuling onTX(const std::vector<unsigned char> &payload, std::shared_ptr<DmaConnection> conn) const override
    {
        const auto bytes = QByteArray::fromRawData(reinterpret_cast<const char *>(payload.data()), static_cast<qsizetype>(payload.size()));
        if (!conn || !Cdl5::decodeCommand(bytes)) {
            Q_EMIT logMessage("CDL5 未连接或采集命令无效");
            return {};
        }
        return {{payload.begin(), payload.end()}, TXRuling::Encode};
    }
    bool sendStop(const DmaConnection &conn, Frame *frame) const
    {
        if (frame && frame->stopSent) return true;
        try {
            sendControl(conn, CDL5_CTRL_STOP, "CDL5 control STOP");
            if (frame) frame->stopSent = true;
            return true;
        } catch (const std::exception &error) {
            Q_EMIT logMessage(error.what());
            return false;
        }
    }
    void resetDma(const DmaConnection &conn) const
    {
        try {
            systemCheck(::ioctl(conn.dmaDescriptor(), CDL5_DMA_RESET) == 0, "CDL5 DMA RESET");
        } catch (const std::exception &error) {
            Q_EMIT logMessage(error.what());
        }
    }
    // Call with gate_ held. A queued completion can only retire its own frame.
    std::shared_ptr<Frame> takeCompletedFrame(const std::shared_ptr<Frame> &frame) const
    {
        if (!frame || frame_ != frame || !frame->completion) return {};
        return std::exchange(frame_, {});
    }

    void finishCapture(const DmaConnection &conn, Frame &frame) const
    {
        if (frame.completion == Completion::WaitFailed)
            resetDma(conn);
        else
            (void)sendStop(conn, &frame); // Clear the single-shot enable after DMA finishes.
    }

    bool startCapture(const DmaConnection &conn, quint32 seconds) const
    {
        auto frame = std::make_shared<Frame>();
        bool dmaStarted = false;
        std::unique_lock lock(gate_);
        if (auto previous = takeCompletedFrame(frame_)) {
            // Settle an already reported RESET before arming the next frame.
            lock.unlock();
            finishCapture(conn, *previous);
            lock.lock();
        }
        try {
            const auto state = queryControl(conn);
            const bool adcAndJesdReady = hasFlags(state, CDL5_CTRL_ADC_AC_READY | CDL5_CTRL_JESD_READY);
            if (!adcAndJesdReady || !hasFlags(state, CDL5_CTRL_STOPPED)) {
                lock.unlock();
                Q_EMIT logMessage(adcAndJesdReady ? "FPGA is not stopped" : "CDL5 ADC AC or JESD is not ready");
                return false;
            }
            const quint32 geometry = state.geometry;
            const quint32 gates = (geometry >> 8) & 0xffff;
            const quint32 bins = geometry & 0xff;
            const auto frameBytes = quint64(state.frame_words) * 4;
            require((geometry >> 28) == quint32(Cdl5::Profile) && gates == quint32(Cdl5::Rows) && bins == quint32(Cdl5::Columns)
                    && ((geometry >> 24) & 0xf) == quint32(Cdl5::Lanes)
                    && (state.active_mask & 0x1f) == ((1u << Cdl5::Channels) - 1)
                    && frameBytes == (quint64(gates) * bins + 1) * Cdl5::RecordBytes
                    && frameBytes <= conn.capacity(), "Unsupported frame geometry or DMA capacity");
            const auto &active = state.capture;
            const auto period = active.trigger_period;
            require(period != 0, "FPGA trigger period is zero");
            const auto accum = (quint64(seconds) * 250000000 + period - 1) / period;
            require(accum && accum <= CDL5_CTRL_MAX_ACCUM_COUNT, "Accumulation does not fit FPGA register");
            if (active.bin_start != StartBin || active.accum_count != accum) {
                auto config = active;
                config.bin_start = StartBin;
                config.accum_count = static_cast<quint32>(accum);
                sendControl(conn, CDL5_CTRL_SET_CAPTURE_CONFIG, "CDL5 control SET_CAPTURE_CONFIG", config);
            }
            cdl5_dma_ioc request{};
            request.length = static_cast<quint32>(frameBytes);
            systemCheck(::ioctl(conn.dmaDescriptor(), CDL5_DMA_START, &request) == 0, "DMA START");
            dmaStarted = true;
            frame_.reset(); // The proxy can now reuse the old receive buffer.
            sendControl(conn, CDL5_CTRL_TRIGGER_SINGLE, "CDL5 control TRIGGER_SINGLE");
            frame->bytes = static_cast<quint32>(frameBytes);
            frame->deadline = Clock::now() + std::chrono::seconds(seconds + 3);
            frame_ = frame;
            return true;
        } catch (const std::exception &error) {
            lock.unlock();
            // A rejected START leaves any existing DMA alone. Once armed,
            // a rejected trigger leaves a transfer which needs cancelling.
            if (dmaStarted) resetDma(conn);
            Q_EMIT logMessage(error.what());
            return false;
        }
    }
    void receiveFrame(const std::shared_ptr<DmaConnection> &conn, const Frame &frame,
                      const cdl5_dma_ioc &request, const FrameSink &sink)
    {
        require(request.status == 0 && request.transferred == frame.bytes, "DMA transfer incomplete");
        systemCheck(::lseek(conn->dmaDescriptor(), 0, SEEK_SET) == 0, "DMA rewind");
        const auto at = std::chrono::system_clock::now();
        for (quint64 sent = 0; sent < frame.bytes;) {
            const auto length = static_cast<qsizetype>(std::min<quint64>(Cdl5::ChunkBytes, frame.bytes - sent));
            QByteArray bytes(length, Qt::Uninitialized);
            for (qsizetype done = 0; done != length;) {
                if (isInterruptionRequested()) return;
                const auto count = ::read(conn->dmaDescriptor(), bytes.data() + done, static_cast<size_t>(length - done));
                if (count < 0 && errno == EINTR) continue;
                systemCheck(count >= 0, "DMA read");
                require(count != 0, "Unexpected DMA EOF");
                done += count;
            }
            if (isInterruptionRequested()) return;
            sink(conn, {reinterpret_cast<const unsigned char *>(bytes.constData()), static_cast<std::size_t>(bytes.size())}, at); // Synchronous borrow; queued consumers must copy before this block is released.
            sent += static_cast<quint64>(length);
        }
    }
    bool connLoop(std::shared_ptr<DmaConnection> conn, FrameSink sink) override
    {
        while (!isInterruptionRequested()) {
            const auto nextWait = Clock::now() + WaitInterval;
            cdl5_dma_ioc request{};
            request.timeout_ms = WaitInterval.count();
            std::shared_ptr<Frame> frame;
            int result;
            int error;
            bool retry;
            {
                std::unique_lock lock(gate_);
                if (isInterruptionRequested()) return true;
                // WAIT_KEEP can release the proxy buffer before returning.
                // Pair its result with the frame before START can reuse it.
                result = ::ioctl(conn->dmaDescriptor(), CDL5_DMA_WAIT_KEEP, &request);
                error = errno;
                if (isInterruptionRequested()) return true;
                frame = frame_;
                retry = result != 0 && (error == EINVAL || error == EAGAIN || error == EINTR);
                if (!frame || frame->completion || (retry && Clock::now() < frame->deadline)) {
                    const bool idleError = result != 0 && !retry &&
                                           (!frame || frame->completion == Completion::DmaFinished);
                    // Idle EINVAL is immediate. A full kernel wait already spent this interval.
                    wake_.wait_until(lock, nextWait, [&] { return isInterruptionRequested(); });
                    lock.unlock();
                    if (idleError && !isInterruptionRequested())
                        Q_EMIT logMessage(std::system_error(error, std::generic_category(), "DMA WAIT_KEEP").what());
                    continue;
                }
                frame->completion = result == 0 ? Completion::DmaFinished : Completion::WaitFailed;
            }
            if (result != 0) {
                Q_EMIT logMessage(retry ? "DMA completion timed out"
                                        : std::system_error(error, std::generic_category(), "DMA WAIT_KEEP").what());
            }
            QMetaObject::invokeMethod(this,
                [this, device = std::weak_ptr<DmaConnection>(conn), completed = std::weak_ptr<Frame>(frame)] {
                    const auto connection = device.lock();
                    if (!connection) return;
                    std::shared_ptr<Frame> finished;
                    {
                        const std::lock_guard lock(gate_);
                        finished = takeCompletedFrame(completed.lock());
                    }
                    if (finished) finishCapture(*connection, *finished);
                }, Qt::QueuedConnection);
            if (result == 0) {
                try {
                    receiveFrame(conn, *frame, request, sink);
                } catch (const std::exception &failure) {
                    Q_EMIT logMessage(failure.what());
                }
            }
        }
        return true;
    }
    mutable std::mutex gate_;
    mutable std::condition_variable wake_;
    mutable std::shared_ptr<Frame> frame_; // Written by the owner under gate_.
};

static_assert(!std::is_destructible_v<Cdl5DmaHandle>);
