#include <vector>
#include <QSemaphore>
#include <string>
#include <thread>
#include "CallbackHandle.h"
#include "DmaFixture.h"

// 将既有 Qt 测试命令转换为自有字节。
static std::vector<unsigned char> sendBytes(const QByteArray &bytes)
{
    return {reinterpret_cast<const unsigned char *>(bytes.constData()),
            reinterpret_cast<const unsigned char *>(bytes.constData()) + bytes.size()};
}

static void awaitCleanup(int count, int aborts = 0)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    while ((stops < count || resets < aborts) && std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    check(stops == count && resets == aborts, "owner submits the expected stop and cancellation commands");
}

int main(int argc,char **argv)
{
    QCoreApplication app(argc,argv);
    const DmaParameters params{"/fake/dma", "/fake/ctrl"};
    {
        prepare();
        boardState.flags = AdcReady;
        CallbackHandle<Cdl5DmaHandle> handle([&](const QByteArray &bytes,RxTime) {
            chunks.emplace_back(bytes.constData(), bytes.size());
            if(chunks.size()==1801) delivered.release();
        });
        QObject::connect(&handle,&Cdl5DmaHandle::connectionChanged,&handle,[](HandleCore::ResourcePhase phase) { if(phase == HandleCore::ResourcePhase::Acquired)connected.release(); },Qt::DirectConnection);
        QObject::connect(&handle,&Cdl5DmaHandle::logMessage,&handle,[](const std::string &utf8Message) { const QString s = QString::fromUtf8(utf8Message.data(), qsizetype(utf8Message.size())); ++logs;std::cerr<<s.toStdString()<<'\n'; },Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "open with ADC ready while FPGA is active");
        check(openQueries == 1 && adcCommands == 0 && captureConfigs == 0 &&
              boardState.capture.bin_start == 40 && applying.accum_count == 0,
              "one open query finds the ADC ready and leaves capture configuration for start");
        check(idlePolled.tryAcquire(2, 2000) && !armed, "worker keeps polling with no capture");
        check(std::chrono::steady_clock::duration(secondIdleAt - firstIdleAt) >= std::chrono::milliseconds(80),
              "idle EINVAL yields a full polling interval rather than a busy loop");
        check(!handle.send(sendBytes(QByteArray("bad"))),"bad command rejected");
        const auto start = sendBytes(Cdl5::command(1));
        check(!handle.send(start) && handle.isOpen() && ownerQueries == 1 && openQueries == 1 &&
              captureConfigs == 0 && starts == 0 && stops == 0 && resets == 0,
              "active FPGA rejects one start without restarting the connection or touching DMA");
        {
            const std::lock_guard lock(registers);
            boardState.flags |= CDL5_CTRL_STOPPED;
        }
        const int initialQueries = ownerQueries;
        check(handle.send(start) && openQueries == 1, "same connection accepts start after FPGA stops");
        check(ownerQueries == initialQueries + 1 && captureConfigs == 1 && startsWithPendingConfig == 1,
              "one preflight query and one submit before arming DMA with a pending APPLY");
        check(delivered.tryAcquire(1,4000),"full frame delivered");
        awaitCleanup(1);
        QByteArray combined;
        for(size_t i=0;i<chunks.size();++i) {
            check(chunks[i].size()==(i+1==chunks.size()?32:1024),"record-aligned tail");combined+=chunks[i];
        }
        check(combined==source,"short reads and EINTR preserve every byte");
        chunks.clear();
        const int nextQueries = ownerQueries;
        check(handle.send(sendBytes(Cdl5::command(1))), "start again using the active configuration");
        check(ownerQueries == nextQueries + 1 && captureConfigs == 1 && startsWithPendingConfig == 1,
              "matching active values skip SET");
        check(delivered.tryAcquire(1,4000), "second full frame delivered");
        awaitCleanup(2);
        handle.close();
        check(starts == 2 && resets == 0 && !handle.isRunning(), "repeated normal frames need no reset");
        check(handle.open(params)&&connected.tryAcquire(1,2000),"reopen");
        check(openQueries == 2 && adcCommands == 0 && captureConfigs == 1,
              "reopen only queries without submitting commands");
        handle.close();
        check(resets == 0, "closing while idle needs no reset");
    }
    for (const auto call : {DmaCall::Wait, DmaCall::WaitReturn, DmaCall::Read}) {
        prepare();
        pauseAt = call;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &bytes, RxTime) {
            chunks.emplace_back(bytes.constData(), bytes.size());
            if (chunks.size() % 1801 == 0) delivered.release();
        });
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle, [](HandleCore::ResourcePhase phase) {
            if (phase == HandleCore::ResourcePhase::Acquired) connected.release();
        }, Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "drain probe connected");
        const auto start = sendBytes(Cdl5::command(1));
        check(handle.send(start) && dmaEntered.tryAcquire(1, 2000),
              "worker entered the selected DMA call");
        if (call == DmaCall::Wait) {
            fault = Fault::Stop;
            check(!handle.send(sendBytes(Cdl5::command(0))) && armed && stops == 0 && resets == 0,
                  "one STOP failure leaves the DMA transfer alone");
            fault = Fault::None;
        }
        check(handle.send(sendBytes(Cdl5::command(0))) && workerInDma && stops == 1 && resets == 0,
              "STOP returns immediately and preserves the in-progress wait or read");
        if (call == DmaCall::Wait) {
            check(armed, "STOP keeps DMA armed until the tail arrives");
            while (idlePolled.tryAcquire()) {}
            releaseDmaCall.release();
            check(delivered.tryAcquire(1, 4000) && idlePolled.tryAcquire(1, 1000),
                  "worker consumes the tail and resumes idle polling");
            // Do not run the queued completion yet. START must settle the
            // released buffer itself and ignore that old queued callback.
            check(handle.send(start) && starts == 2 && resets == 0,
                  "restart after buffer release works before the queued completion runs");
            check(delivered.tryAcquire(1, 4000), "restart delivers its own complete frame");
            awaitCleanup(2);
        } else {
            check(!armed, "driver clears in_flight before read");
            if (call == DmaCall::WaitReturn) {
                pauseAt = DmaCall::Read;
                QSemaphore startRequested;
                const std::jthread returnFromWait([&] {
                    check(startRequested.tryAcquire(1, 2000), "new START requested");
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    check(starts == 1, "the old WAIT result is matched before START can reuse its buffer");
                    releaseDmaCall.release();
                });
                startRequested.release();
                check(handle.send(start) && starts == 2, "new START proceeds after the old WAIT returns");
                check(dmaEntered.tryAcquire(1, 2000), "old frame read is paused before reaching the proxy");
            } else {
                check(handle.send(start) && starts == 2 && armed,
                      "the proxy can accept START while the old read is still in progress");
            }
            releaseDmaCall.release();
            check(delivered.tryAcquire(1, 4000), "worker resumes WAIT_KEEP and delivers the new frame");
            awaitCleanup(2);
        }
        handle.close();
        check(!handle.isRunning() && !armed && resets == 0 && softResets == 0 &&
              chunks.size() == (call == DmaCall::Wait ? 3602u : 1801u),
              "STOP drains a frame and a superseding START can discard the old frame");
    }
    {
        prepare();
        pauseAt = DmaCall::Read;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &, RxTime) {
            check(false, "close need not drain a blocked read");
        });
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle, [](HandleCore::ResourcePhase phase) {
            if (phase == HandleCore::ResourcePhase::Acquired) connected.release();
        }, Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000) &&
              handle.send(sendBytes(Cdl5::command(1))) && dmaEntered.tryAcquire(1, 2000),
              "close probe pauses in read");
        const std::jthread release([&] {
            check(stopIssued.tryAcquire(1, 2000), "close submits STOP");
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (!handle.isInterruptionRequested() && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            check(handle.isInterruptionRequested(), "close interrupts the worker before waiting for it");
            releaseDmaCall.release();
        });
        handle.close();
        check(!handle.isRunning() && !handle.isOpen() && dmaCloses == 1 && resets == 0 && softResets == 0,
              "close joins the worker and releases DMA without a frame drain");
    }
    {
        prepare();
        QSemaphore enterReceiveLoop;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &bytes, RxTime) {
            chunks.emplace_back(bytes.constData(), bytes.size());
            if (chunks.size() == 1801) delivered.release();
        });
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle, [&](HandleCore::ResourcePhase phase) {
            if (phase == HandleCore::ResourcePhase::Acquired) {
                connected.release();
                check(enterReceiveLoop.tryAcquire(1, 3000), "test releases the worker to enter connLoop");
            }
        }, Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "connection published before connLoop");
        check(handle.send(sendBytes(Cdl5::command(1))), "owner can start as soon as connection is published");
        check(handle.send(sendBytes(Cdl5::command(0))) && waits == 0 && armed && resets == 0,
              "STOP before the first worker poll preserves DMA");
        enterReceiveLoop.release();
        check(delivered.tryAcquire(1, 4000), "first worker poll receives the preserved frame");
        handle.close();
        check(stops == 1 && resets == 0 && !handle.isRunning(), "close settles the frame even with the owner queue pending");
    }
    {
        prepare();
        fault = Fault::NoFrame;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &, RxTime) {
            check(false, "missing frame produces no data");
        });
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle, [](HandleCore::ResourcePhase phase) {
            if (phase == HandleCore::ResourcePhase::Acquired) connected.release();
        }, Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "timeout probe connected");
        check(handle.send(sendBytes(Cdl5::command(1))) &&
              handle.send(sendBytes(Cdl5::command(0))) && armed && resets == 0,
              "normal STOP leaves a missing-frame DMA armed initially");
        {
            const std::lock_guard lock(registers);
            boardState.flags |= CDL5_CTRL_STOPPED;
        }
        check(!handle.send(sendBytes(Cdl5::command(1))) && busyStarts == 1 && armed && resets == 0,
              "proxy rejects START while DMA is armed and the old frame stays in place");
        awaitCleanup(1, 1);
        check(!armed && softResets == 0 && ownerQueries == 2 && openQueries == 1 && handle.isOpen(),
              "deadline submits one RESET without querying FPGA or reconnecting");
        handle.close();
    }

    {
        prepare();
        fault = Fault::IdleAfterFrame;
        QSemaphore waitError;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &bytes, RxTime) {
            chunks.emplace_back(bytes.constData(), bytes.size());
            if (chunks.size() == 1801) delivered.release();
        });
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle, [](HandleCore::ResourcePhase phase) {
            if (phase == HandleCore::ResourcePhase::Acquired) connected.release();
        }, Qt::DirectConnection);
        QObject::connect(&handle, &Cdl5DmaHandle::logMessage, &handle, [&](const std::string &message) {
            if (message.starts_with("DMA WAIT_KEEP")) waitError.release();
        }, Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "idle error probe connected");
        check(handle.send(sendBytes(Cdl5::command(1))) &&
              delivered.tryAcquire(1, 4000) && waitError.tryAcquire(1, 2000),
              "idle WAIT fails after delivery while the owner callback is still queued");
        awaitCleanup(1);
        check(handle.isOpen() && !triggered && resets == 0 && softResets == 0 && openQueries == 1,
              "an idle error leaves the completed frame and the connection alone");
        handle.close();
    }
    prepare();
    boardState.geometry = (boardState.geometry & ~(15u << 24)) | (5u << 24);
    {
        QSemaphore rejected;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &,RxTime) { check(false,"invalid geometry cannot upload"); });
        QObject::connect(&handle,&Cdl5DmaHandle::connectionChanged,&handle,[](HandleCore::ResourcePhase phase) {
            if(phase == HandleCore::ResourcePhase::Acquired) connected.release();
        },Qt::DirectConnection);
        QObject::connect(&handle,&Cdl5DmaHandle::logMessage,&handle,[&](const std::string &utf8Message) { const QString s = QString::fromUtf8(utf8Message.data(), qsizetype(utf8Message.size()));
            if(s.startsWith("Unsupported")) rejected.release();
        },Qt::DirectConnection);
        check(handle.open(params)&&connected.tryAcquire(1,2000),"geometry probe connected");
        check(!handle.send(sendBytes(Cdl5::command(1))) && rejected.tryAcquire(1,2000),
              "owner rejects the mismatched lane count synchronously");
        handle.close();
        check(starts==0&&resets==0&&boardState.capture.accum_count==0,"invalid profile does not arm DMA or set accumulation");
    }
    {
        prepare();
        fault = Fault::DeferredConfig;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &bytes, RxTime) {
            chunks.emplace_back(bytes.constData(), bytes.size());
            if (chunks.size() == 1801) delivered.release();
        });
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle, [](HandleCore::ResourcePhase phase) {
            if (phase == HandleCore::ResourcePhase::Acquired) connected.release();
        }, Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "pending configuration probe connected");
        check(handle.send(sendBytes(Cdl5::command(1))), "unapplied config does not delay trigger");
        check(starts == 1 && ownerQueries == 1 && captureConfigs == 1,
              "one preflight query and SET before DMA START and direct trigger");
        {
            const std::lock_guard lock(registers);
            check(triggered && applying.bin_start == 15 && applying.accum_count != 0 && boardState.capture.bin_start == 40,
                  "FPGA trigger issued while the active registers still show the old bin");
        }
        check(delivered.tryAcquire(1, 4000), "direct trigger delivered a frame");
        awaitCleanup(1);
        handle.close();
    }
    for(auto fail:{Fault::SetConfig, Fault::Start, Fault::Trigger, Fault::Wait, Fault::Read, Fault::ShortTransfer}) {
        prepare();fault=fail;QSemaphore error;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &bytes, RxTime) {
            check(fault == Fault::None, "failed capture cannot upload");
            chunks.emplace_back(bytes.constData(), bytes.size());
            if (chunks.size() == 1801) delivered.release();
        });
        QObject::connect(&handle,&Cdl5DmaHandle::connectionChanged,&handle,[](HandleCore::ResourcePhase phase) { if(phase == HandleCore::ResourcePhase::Acquired)connected.release(); },Qt::DirectConnection);
        QObject::connect(&handle,&Cdl5DmaHandle::logMessage,&handle,[&](const std::string &utf8Message) { const QString s = QString::fromUtf8(utf8Message.data(), qsizetype(utf8Message.size()));
            if(s.startsWith("DMA")||s.startsWith("Unexpected")||s.startsWith("CDL5 control")) error.release();
        },Qt::DirectConnection);
        check(handle.open(params)&&connected.tryAcquire(1,2000),"error probe connected");
        const bool started = handle.send(sendBytes(Cdl5::command(1)));
        check(started == (fail == Fault::Wait || fail == Fault::Read || fail == Fault::ShortTransfer),
              "start and configuration failures are synchronous");
        check(error.tryAcquire(1,2000),"failure diagnosed");
        const int aborts = (fail == Fault::Trigger || fail == Fault::Wait) ? 1 : 0;
        const int normalStops = (fail == Fault::Read || fail == Fault::ShortTransfer) ? 1 : 0;
        awaitCleanup(normalStops, aborts);
        check(handle.isOpen() && openQueries == 1 && ownerQueries == 1 &&
              softResets == 0 && resets == aborts && reads == 0,
              "fault has no control readback, soft reset or reconnect");
        if (fail == Fault::SetConfig) check(starts == 0, "failed SET prevents DMA START");
        fault = Fault::None;
        if (fail == Fault::Wait) {
            // Model the FPGA settling before the next request's QUERY.
            const std::lock_guard lock(registers);
            triggered = framePending = false;
            boardState.flags |= CDL5_CTRL_STOPPED;
        }
        check(handle.send(sendBytes(Cdl5::command(1))) && delivered.tryAcquire(1, 4000),
              "the same worker can receive the next capture after a fault");
        awaitCleanup(normalStops + 1, aborts);
        handle.close();
        check(resets == aborts && !handle.isRunning() && !triggered, "worker joins without extra recovery");
    }
    {
        prepare();
        boardState.flags = CDL5_CTRL_STOPPED;
        fault = Fault::SetAdc;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &bytes, RxTime) {
            chunks.emplace_back(bytes.constData(), bytes.size());
            if (chunks.size() == 1801) delivered.release();
        });
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle,
                         [](HandleCore::ResourcePhase phase) {
                             if (phase == HandleCore::ResourcePhase::Acquired) connected.release();
                         },
                         Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "failed AC command still publishes the connection");
        check(openQueries == 1 && adcCommands == 1 && captureConfigs == 0 && resets == 0 && stops == 0,
              "open submits AC once and keeps the connection on failure");
        fault = Fault::None;
        const auto start = sendBytes(Cdl5::command(1));
        for (const auto adcFlags : {0u, CDL5_CTRL_ADC_BUSY, CDL5_CTRL_ADC_ERROR, CDL5_CTRL_ADC_AC_READY}) {
            {
                const std::lock_guard lock(registers);
                boardState.flags = CDL5_CTRL_STOPPED | adcFlags;
            }
            const int previousQueries = ownerQueries;
            check(!handle.send(start), "old, busy, error or missing JESD status rejects this start");
            check(handle.isOpen() && ownerQueries == previousQueries + 1 && openQueries == 1 &&
                  adcCommands == 1 && captureConfigs == 0 && starts == 0 && stops == 0 && resets == 0,
                  "unready start queries once and leaves the connection and DMA alone");
        }
        {
            const std::lock_guard lock(registers);
            boardState.flags = CDL5_CTRL_STOPPED | AdcReady;
        }
        check(handle.send(start) && captureConfigs == 1 && adcCommands == 1 &&
              openQueries == 1, "same connection configures capture once AC and JESD are ready");
        check(delivered.tryAcquire(1, 4000), "ready capture delivers the frame");
        awaitCleanup(1);
        handle.close();
    }
    {
        prepare();
        boardState.flags = CDL5_CTRL_ADC_BUSY;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &, RxTime) {});
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle,
                         [](HandleCore::ResourcePhase phase) {
                             if (phase == HandleCore::ResourcePhase::Acquired) connected.release();
                         }, Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "open completes with ADC busy and FPGA active");
        check(openQueries == 1 && adcCommands == 0 && captureConfigs == 0,
              "open leaves the in-progress ADC change alone");
        check(!handle.send(sendBytes(Cdl5::command(1))) && handle.isOpen(), "busy start can be rejected while connected");
        handle.close();
        check(!handle.isOpen() && starts == 0 && stops == 0 && resets == 0, "unready open and close need no DMA cleanup");
        prepare();
        check(handle.open(params) && connected.tryAcquire(1, 2000), "reopen after closing with ADC busy");
        handle.close();
    }
    {
        prepare();
        boardState.flags = 0;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &, RxTime) {});
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle, [](HandleCore::ResourcePhase phase) {
            if (phase == HandleCore::ResourcePhase::Acquired) connected.release();
        }, Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "active FPGA still opens the connection");
        check(handle.isOpen() && openQueries == 1 && adcCommands == 0,
              "active FPGA defers the AC command");
        handle.close();
    }
    std::cout << "PASS AC and SET failure, DMA start, frame replacement, stop, reset and close\n";
}
