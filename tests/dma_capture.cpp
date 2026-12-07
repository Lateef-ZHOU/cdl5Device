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

static std::jthread releaseAfterStop()
{
    return std::jthread([] {
        check(stopIssued.tryAcquire(1, 2000), "owner issues STOP during the blocked DMA call");
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        check(workerInDma && resets == 0, "graceful close preserves the worker's DMA buffer");
        releaseDmaCall.release();
    });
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
    for (const auto call : {DmaCall::Wait, DmaCall::Read}) {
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
        check(handle.send(sendBytes(Cdl5::command(0))) && workerInDma && stops == 1 && resets == 0,
              "STOP returns immediately and preserves the in-progress wait or read");
        check(!handle.send(start) && starts == 1, "START cannot replace a frame still owned by the worker");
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
            check(!armed, "driver clears in_flight before read, while Handle still owns the buffer");
            const auto release = releaseAfterStop();
            handle.close();
            check(delivered.tryAcquire(), "synchronous close still drains the current read");
        }
        handle.close();
        check(!handle.isRunning() && !armed && resets == 0 && softResets == 0 &&
              chunks.size() == (call == DmaCall::Wait ? 3602u : 1801u),
              "graceful stop and close preserve complete frames without either reset");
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
        awaitCleanup(1, 1);
        check(!armed && softResets == 1, "deadline aborts a missing frame and recovers FPGA once");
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
        check(connected.tryAcquire(1, 3500) && !triggered && resets == 0 && softResets == 0,
              "owner clears PL_ENABLE before reconnect, without cancelling a completed DMA");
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
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &,RxTime) { check(false,"failed capture cannot upload"); });
        QObject::connect(&handle,&Cdl5DmaHandle::connectionChanged,&handle,[](HandleCore::ResourcePhase phase) { if(phase == HandleCore::ResourcePhase::Acquired)connected.release(); },Qt::DirectConnection);
        QObject::connect(&handle,&Cdl5DmaHandle::logMessage,&handle,[&](const std::string &utf8Message) { const QString s = QString::fromUtf8(utf8Message.data(), qsizetype(utf8Message.size()));
            if(s.startsWith("DMA")||s.startsWith("Unexpected")||s.startsWith("CDL5 control")) error.release();
        },Qt::DirectConnection);
        check(handle.open(params)&&connected.tryAcquire(1,2000),"error probe connected");
        const bool started = handle.send(sendBytes(Cdl5::command(1)));
        check(started == (fail == Fault::Wait || fail == Fault::Read || fail == Fault::ShortTransfer),
              "start and configuration failures are synchronous");
        check(error.tryAcquire(1,2000),"failure diagnosed");
        const int aborts = (fail == Fault::Start || fail == Fault::Trigger || fail == Fault::Wait) ? 1 : 0;
        awaitCleanup(1, aborts);
        if (fail == Fault::Wait)
            check(connected.tryAcquire(1, 3500), "receive error reconnects after owner cleanup");
        handle.close();
        check(resets == aborts && !handle.isRunning() && !triggered, "failed transfer released and worker joined");
        if (fail == Fault::SetConfig) check(starts == 0, "failed SET prevents DMA START");
        if (!started) check(reads == 0, "worker never delivers a partially started frame");
        check(softResets==(fail==Fault::Wait ? 1 : 0),"only a stuck FPGA receives a soft reset");
    }
    {
        prepare();
        boardState.flags = CDL5_CTRL_STOPPED;
        CallbackHandle<Cdl5DmaHandle> handle([](const QByteArray &bytes, RxTime) {
            chunks.emplace_back(bytes.constData(), bytes.size());
            if (chunks.size() == 1801) delivered.release();
        });
        QObject::connect(&handle, &Cdl5DmaHandle::connectionChanged, &handle,
                         [](HandleCore::ResourcePhase phase) {
                             if (phase == HandleCore::ResourcePhase::Acquired) connected.release();
                         },
                         Qt::DirectConnection);
        check(handle.open(params) && connected.tryAcquire(1, 2000), "open publishes before AC becomes ready");
        check(openQueries == 1 && adcCommands == 1 && captureConfigs == 0, "open submits AC once and returns");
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
        check(handle.open(params) && handle.wait(2000), "open finishes when AC is needed but FPGA is active");
        check(!handle.isOpen() && openQueries == 1 && adcCommands == 0,
              "active FPGA blocks an open that would need to change ADC coupling");
    }
    std::cout<<"PASS ADC readiness, direct trigger, frame delivery, stop, cancellation and reconnect with mocked hardware\n";
}
