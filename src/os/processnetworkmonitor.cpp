/*
 * Tux Manager - Linux system monitor
 * Copyright (C) 2026 Petr Bena <petr@bena.rocks>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "processnetworkmonitor.h"

#include "configuration.h"
#include "logger.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QMetaObject>
#include <QMutexLocker>
#include <QSet>
#include <QStandardPaths>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <utility>

using namespace OS;

namespace
{
    constexpr qint64 MIN_UNPRIVILEGED_NET_SAMPLE_MS = 50;
    constexpr qint64 INPROCESS_EMIT_MS = 250;
} // namespace

ProcessNetworkMonitor::ProcessNetworkMonitor(QObject *parent)
    : QObject(parent)
{
    qRegisterMetaType<OS::ProcessNetworkMonitor::ElevationState>("OS::ProcessNetworkMonitor::ElevationState");
}

ProcessNetworkMonitor::~ProcessNetworkMonitor()
{
    this->StopElevated();
}

ProcessNetworkMonitor::ElevationState ProcessNetworkMonitor::GetState() const
{
    return static_cast<ElevationState>(this->m_state.load(std::memory_order_acquire));
}

bool ProcessNetworkMonitor::IsElevatedActive() const
{
    return this->GetState() == ElevationState::Active;
}

void ProcessNetworkMonitor::StartElevated()
{
    if (this->GetState() != ElevationState::Unprivileged)
        return;

    if (CFG->IsSuperuser)
    {
        this->m_inProcessFailed.store(false, std::memory_order_release);
        this->startInProcess(true);
        return;
    }

    const QString pkexecPath = QStandardPaths::findExecutable(QStringLiteral("pkexec"));
    if (pkexecPath.isEmpty())
    {
        emit this->errorOccurred(tr("Could not find 'pkexec' (PolicyKit), which is required to elevate privileges."));
        return;
    }

    QString helperExe;
    const QByteArray appImageEnv = qgetenv("APPIMAGE");
    if (!appImageEnv.isEmpty())
    {
        const QString appImagePath = QString::fromLocal8Bit(appImageEnv);
        const QFileInfo fi(appImagePath);
        if (fi.exists() && fi.isExecutable())
            helperExe = appImagePath;
    }
    if (helperExe.isEmpty())
        helperExe = QCoreApplication::applicationFilePath();

    if (helperExe.isEmpty())
    {
        emit this->errorOccurred(tr("Could not resolve executable path for elevated network helper."));
        return;
    }

    this->clearElevatedAccumulator();
    this->m_stdoutBuffer.clear();
    this->m_stderrBuffer.clear();
    this->m_sawReady = false;
    this->m_sawProtocolError = false;
    this->m_stopRequested = false;
    this->m_inFrame = false;
    this->m_currentFrameElapsedMs = 0;
    this->m_currentFrameDeltas.clear();

    this->m_helperProcess = new QProcess(this);
    connect(this->m_helperProcess, &QProcess::readyReadStandardOutput, this, [this]()
    {
        this->drainHelperStdout();
    });
    connect(this->m_helperProcess, &QProcess::readyReadStandardError, this, [this]()
    {
        if (!this->m_helperProcess)
            return;
        if (this->m_stderrBuffer.size() < 4096)
            this->m_stderrBuffer.append(this->m_helperProcess->readAllStandardError().left(4096 - this->m_stderrBuffer.size()));
        else
            this->m_helperProcess->readAllStandardError();
    });
    connect(this->m_helperProcess, &QProcess::errorOccurred, this, [this](QProcess::ProcessError procError)
    {
        if (!this->m_stopRequested && procError == QProcess::FailedToStart)
        {
            emit this->errorOccurred(tr("Failed to launch pkexec for elevated network monitoring."));
            if (this->m_helperProcess)
            {
                this->m_helperProcess->disconnect(this);
                this->m_helperProcess->deleteLater();
                this->m_helperProcess = nullptr;
            }
            this->setState(ElevationState::Unprivileged);
        }
    });
    connect(this->m_helperProcess,
            qOverload<int, QProcess::ExitStatus>(&QProcess::finished),
            this,
            &ProcessNetworkMonitor::onHelperFinished);

    this->setState(ElevationState::Starting);
    this->m_helperProcess->start(pkexecPath, { helperExe, QStringLiteral("--net-helper") });
}

void ProcessNetworkMonitor::EnsureInProcessStarted()
{
    if (!CFG->IsSuperuser)
        return;
    if (this->GetState() != ElevationState::Unprivileged)
        return;
    if (this->m_inProcessFailed.load(std::memory_order_acquire))
        return;

    this->startInProcess(false);
}

void ProcessNetworkMonitor::StopElevated()
{
    this->m_stopRequested = true;

    if (this->m_helperProcess)
    {
        QProcess *proc = this->m_helperProcess;
        this->m_helperProcess = nullptr;
        proc->disconnect(this);

        if (proc->state() != QProcess::NotRunning)
        {
            proc->write("QUIT\n");
            proc->closeWriteChannel();
            if (!proc->waitForFinished(500))
            {
                proc->terminate();
                if (!proc->waitForFinished(200))
                {
                    proc->kill();
                    proc->waitForFinished(200);
                }
            }
        }
        delete proc;
    }

    this->stopInProcess();
    this->clearElevatedAccumulator();

    this->m_stdoutBuffer.clear();
    this->m_stderrBuffer.clear();
    this->m_sawReady = false;
    this->m_sawProtocolError = false;
    this->m_inFrame = false;
    this->m_currentFrameElapsedMs = 0;
    this->m_currentFrameDeltas.clear();

    this->setState(ElevationState::Unprivileged);
}

void ProcessNetworkMonitor::SetPaused(bool paused)
{
    if (this->m_paused == paused)
        return;

    this->m_paused = paused;

    if (!paused)
        this->clearElevatedAccumulator();

    if (this->m_inProcessThread.joinable())
    {
        this->m_threadPaused.store(paused, std::memory_order_release);
        if (this->m_wakeupPipe[1] >= 0)
        {
            const char wake = 1;
            const ssize_t written = ::write(this->m_wakeupPipe[1], &wake, 1);
            Q_UNUSED(written);
        }
        return;
    }

    if (this->m_helperProcess
        && this->m_helperProcess->state() == QProcess::Running
        && this->GetState() == ElevationState::Active)
    {
        this->m_helperProcess->write(paused ? "PAUSE\n" : "RESUME\n");
    }
}

bool ProcessNetworkMonitor::ParseHelperFrameLine(const QString &line)
{
    const QString trimmed = line.trimmed();
    if (trimmed.isEmpty())
        return true;

    if (trimmed == QLatin1String("READY"))
    {
        this->m_sawReady = true;
        this->setState(ElevationState::Active);
        if (this->m_paused && this->m_helperProcess && this->m_helperProcess->state() == QProcess::Running)
            this->m_helperProcess->write("PAUSE\n");
        return true;
    }

    if (trimmed.startsWith(QLatin1String("ERR ")))
    {
        const QString errCode = trimmed.mid(4).trimmed();
        this->m_sawProtocolError = true;
        const QString message = (errCode == QLatin1String("permission_denied"))
                                    ? tr("Insufficient permissions for packet capture (root / CAP_NET_RAW required).")
                                    : tr("Elevated network helper error: %1").arg(errCode);
        emit this->errorOccurred(message);
        return false;
    }

    if (trimmed.startsWith(QLatin1String("BEGIN ")))
    {
        bool ok = false;
        const qint64 elapsedMs = trimmed.mid(6).trimmed().toLongLong(&ok);
        if (!ok || elapsedMs < 0)
        {
            this->m_inFrame = false;
            this->m_currentFrameElapsedMs = 0;
            this->m_currentFrameDeltas.clear();
            return false;
        }

        this->m_inFrame = true;
        this->m_currentFrameElapsedMs = elapsedMs;
        this->m_currentFrameDeltas.clear();
        return true;
    }

    if (trimmed == QLatin1String("END"))
    {
        if (!this->m_inFrame)
            return false;

        {
            QMutexLocker locker(&this->m_accumulatorMutex);
            for (auto it = this->m_currentFrameDeltas.cbegin(); it != this->m_currentFrameDeltas.cend(); ++it)
            {
                this->m_accumulatedDeltas[it.key()].RxBytes += it.value().RxBytes;
                this->m_accumulatedDeltas[it.key()].TxBytes += it.value().TxBytes;
            }
            this->m_accumulatedElapsedMs += this->m_currentFrameElapsedMs;
            this->m_hasPendingElevatedFrame = true;
        }

        this->m_inFrame = false;
        this->m_currentFrameElapsedMs = 0;
        this->m_currentFrameDeltas.clear();
        return true;
    }

    if (!this->m_inFrame)
        return false;

    const QStringList parts = trimmed.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (parts.size() != 3)
        return false;

    bool okPid = false;
    bool okRx = false;
    bool okTx = false;
    const qlonglong pidVal = parts.at(0).toLongLong(&okPid);
    const quint64 rxBytes = parts.at(1).toULongLong(&okRx);
    const quint64 txBytes = parts.at(2).toULongLong(&okTx);

    if (!okPid || !okRx || !okTx || pidVal <= 0)
        return false;

    NetByteDelta &delta = this->m_currentFrameDeltas[static_cast<pid_t>(pidVal)];
    delta.RxBytes += rxBytes;
    delta.TxBytes += txBytes;
    return true;
}

bool ProcessNetworkMonitor::TryConsumeElevatedSample(QHash<pid_t, NetByteDelta> &outDeltas, qint64 &outElapsedMs)
{
    outDeltas.clear();
    outElapsedMs = 0;

    QMutexLocker locker(&this->m_accumulatorMutex);
    const bool isActive = (this->GetState() == ElevationState::Active);
    if (!isActive && !this->m_hasPendingElevatedFrame)
        return false;

    outDeltas = std::move(this->m_accumulatedDeltas);
    this->m_accumulatedDeltas.clear();
    outElapsedMs = this->m_accumulatedElapsedMs;
    this->m_accumulatedElapsedMs = 0;
    this->m_hasPendingElevatedFrame = false;
    return true;
}

void ProcessNetworkMonitor::SampleUnprivileged(QList<Process> &processes, bool isSuperuser, uid_t effectiveUid)
{
    QMutexLocker locker(&this->m_unprivilegedMutex);

    const qint64 elapsedCheckMs = this->m_unprivilegedTimer.isValid()
                                      ? this->m_unprivilegedTimer.elapsed()
                                      : -1;
    if (elapsedCheckMs >= 0 && elapsedCheckMs < MIN_UNPRIVILEGED_NET_SAMPLE_MS && this->m_hasPrevUnprivileged)
    {
        for (Process &proc : processes)
        {
            proc.NetAccurate = false;
            const auto it = this->m_prevProcNetRates.constFind(proc.GetIdentity());
            if (it != this->m_prevProcNetRates.cend())
            {
                proc.NetRxBps = it.value().RxBps;
                proc.NetTxBps = it.value().TxBps;
                proc.NetRatesAvailable = it.value().RatesAvailable;
                proc.NetPermissionDenied = it.value().PermissionDenied;
            }
            else
            {
                proc.NetRxBps = 0.0;
                proc.NetTxBps = 0.0;
                proc.NetRatesAvailable = false;
                proc.NetPermissionDenied = (!isSuperuser && proc.UID != effectiveUid);
            }
        }
        return;
    }

    QHash<quint64, NetHelper::TcpSocketCounters> currentCounters;
    if (!NetHelper::QueryTcpCounters(currentCounters))
    {
        this->m_prevTcpCounters.clear();
        this->m_prevProcNetRates.clear();
        this->m_hasPrevUnprivileged = false;
        this->m_unprivilegedTimer.invalidate();

        for (Process &proc : processes)
        {
            proc.NetRxBps = 0.0;
            proc.NetTxBps = 0.0;
            proc.NetRatesAvailable = false;
            proc.NetAccurate = false;
            proc.NetPermissionDenied = (!isSuperuser && proc.UID != effectiveUid);
        }
        return;
    }

    QSet<quint64> activeInodes;
    activeInodes.reserve(currentCounters.size());
    for (auto it = currentCounters.cbegin(); it != currentCounters.cend(); ++it)
        activeInodes.insert(it.key());

    QHash<quint64, pid_t> inodeToPid;
    QSet<pid_t> permissionDeniedPids;
    NetHelper::ScanProcSocketInodes(inodeToPid, &activeInodes, isSuperuser, effectiveUid, &permissionDeniedPids);

    qint64 elapsedMs = -1;
    if (this->m_unprivilegedTimer.isValid())
        elapsedMs = this->m_unprivilegedTimer.restart();
    else
        this->m_unprivilegedTimer.start();

    if (!this->m_hasPrevUnprivileged || elapsedMs < MIN_UNPRIVILEGED_NET_SAMPLE_MS)
    {
        this->m_prevTcpCounters = std::move(currentCounters);
        this->m_hasPrevUnprivileged = true;
        this->m_prevProcNetRates.clear();
        this->m_prevProcNetRates.reserve(processes.size());

        for (Process &proc : processes)
        {
            const bool denied = (!isSuperuser && (permissionDeniedPids.contains(proc.PID) || proc.UID != effectiveUid));
            proc.NetRxBps = 0.0;
            proc.NetTxBps = 0.0;
            proc.NetRatesAvailable = false;
            proc.NetAccurate = false;
            proc.NetPermissionDenied = denied;
            this->m_prevProcNetRates.insert(proc.GetIdentity(), { 0.0, 0.0, false, denied });
        }
        return;
    }

    const double elapsedSec = static_cast<double>(elapsedMs) / 1000.0;
    QHash<pid_t, NetByteDelta> pidDeltas;

    for (auto it = currentCounters.cbegin(); it != currentCounters.cend(); ++it)
    {
        const pid_t pid = inodeToPid.value(it.key(), 0);
        if (pid <= 0)
            continue;

        const NetHelper::TcpSocketCounters &cur = it.value();
        quint64 dRx = 0;
        quint64 dTx = 0;

        const auto prevIt = this->m_prevTcpCounters.constFind(it.key());
        if (prevIt != this->m_prevTcpCounters.cend())
        {
            dRx = (cur.BytesReceived >= prevIt.value().BytesReceived)
                      ? (cur.BytesReceived - prevIt.value().BytesReceived)
                      : 0ULL;
            dTx = (cur.BytesSent >= prevIt.value().BytesSent)
                      ? (cur.BytesSent - prevIt.value().BytesSent)
                      : 0ULL;
        }
        else
        {
            // Newly opened socket since the previous successful netlink query.
            dRx = cur.BytesReceived;
            dTx = cur.BytesSent;
        }

        NetByteDelta &pidSum = pidDeltas[pid];
        pidSum.RxBytes += dRx;
        pidSum.TxBytes += dTx;
    }

    QHash<Process::Identity, UnprivilegedRateCacheEntry> nextProcRates;
    nextProcRates.reserve(processes.size());

    for (Process &proc : processes)
    {
        const bool denied = (!isSuperuser && (permissionDeniedPids.contains(proc.PID) || proc.UID != effectiveUid));
        proc.NetPermissionDenied = denied;
        proc.NetAccurate = false;

        if (denied)
        {
            proc.NetRxBps = 0.0;
            proc.NetTxBps = 0.0;
            proc.NetRatesAvailable = false;
        }
        else
        {
            const NetByteDelta delta = pidDeltas.value(proc.PID);
            proc.NetRxBps = static_cast<double>(delta.RxBytes) / elapsedSec;
            proc.NetTxBps = static_cast<double>(delta.TxBytes) / elapsedSec;
            proc.NetRatesAvailable = true;
        }

        nextProcRates.insert(proc.GetIdentity(),
                             { proc.NetRxBps, proc.NetTxBps, proc.NetRatesAvailable, proc.NetPermissionDenied });
    }

    this->m_prevTcpCounters = std::move(currentCounters);
    this->m_prevProcNetRates = std::move(nextProcRates);
}

void ProcessNetworkMonitor::FlushUnprivilegedState()
{
    QMutexLocker locker(&this->m_unprivilegedMutex);
    this->m_prevTcpCounters.clear();
    this->m_prevProcNetRates.clear();
    this->m_hasPrevUnprivileged = false;
    this->m_unprivilegedTimer.invalidate();
}

void ProcessNetworkMonitor::setState(ElevationState next)
{
    const int nextVal = static_cast<int>(next);
    if (this->m_state.exchange(nextVal, std::memory_order_acq_rel) != nextVal)
        emit this->stateChanged(next);
}

void ProcessNetworkMonitor::startInProcess(bool emitErrorOnFailure)
{
    this->stopInProcess();

    auto collector = std::make_unique<NetHelperCollector>();
    int errNo = 0;
    QString errStr;
    if (!collector->Open(&errNo, &errStr))
    {
        this->m_inProcessFailed.store(true, std::memory_order_release);
        LOG_WARN(QString("In-process root network capture unavailable (%1); falling back to unprivileged counters").arg(errStr));
        if (emitErrorOnFailure)
            emit this->errorOccurred(tr("Failed to open AF_PACKET socket: %1").arg(errStr));
        this->setState(ElevationState::Unprivileged);
        return;
    }

    if (this->m_paused)
        collector->Close();

    if (::pipe2(this->m_wakeupPipe, O_NONBLOCK | O_CLOEXEC) != 0)
    {
        const QString pipeErr = QString::fromLocal8Bit(std::strerror(errno));
        collector->Close();
        this->m_inProcessFailed.store(true, std::memory_order_release);
        if (emitErrorOnFailure)
            emit this->errorOccurred(tr("Failed to create network monitor wakeup pipe: %1").arg(pipeErr));
        this->setState(ElevationState::Unprivileged);
        return;
    }

    this->clearElevatedAccumulator();
    this->m_threadStop.store(false, std::memory_order_release);
    this->m_threadPaused.store(this->m_paused, std::memory_order_release);
    this->setState(ElevationState::Active);

    this->m_inProcessThread = std::thread([this, col = std::move(collector)]() mutable
    {
        this->inProcessThreadLoop(std::move(col));
    });
}

void ProcessNetworkMonitor::stopInProcess()
{
    this->m_threadStop.store(true, std::memory_order_release);
    if (this->m_wakeupPipe[1] >= 0)
    {
        const char wake = 1;
        const ssize_t written = ::write(this->m_wakeupPipe[1], &wake, 1);
        Q_UNUSED(written);
    }

    if (this->m_inProcessThread.joinable())
        this->m_inProcessThread.join();

    if (this->m_wakeupPipe[0] >= 0)
    {
        ::close(this->m_wakeupPipe[0]);
        this->m_wakeupPipe[0] = -1;
    }
    if (this->m_wakeupPipe[1] >= 0)
    {
        ::close(this->m_wakeupPipe[1]);
        this->m_wakeupPipe[1] = -1;
    }
}

void ProcessNetworkMonitor::inProcessThreadLoop(std::unique_ptr<NetHelperCollector> collector)
{
    bool localPaused = this->m_threadPaused.load(std::memory_order_acquire);
    if (localPaused && collector->IsOpen())
        collector->Close();

    qint64 lastEmitMs = NetHelper::MonotonicMs();

    while (!this->m_threadStop.load(std::memory_order_acquire))
    {
        const bool wantPaused = this->m_threadPaused.load(std::memory_order_acquire);
        if (wantPaused != localPaused)
        {
            if (wantPaused)
            {
                collector->Close();
                collector->ClearAccumulated();
                localPaused = true;
            }
            else
            {
                int errNo = 0;
                QString errStr;
                if (!collector->Open(&errNo, &errStr))
                {
                    this->m_inProcessFailed.store(true, std::memory_order_release);
                    QMetaObject::invokeMethod(this, [this]()
                    {
                        this->StopElevated();
                    }, Qt::QueuedConnection);
                    return;
                }
                collector->ClearAccumulated();
                lastEmitMs = NetHelper::MonotonicMs();
                localPaused = false;
            }
        }

        struct pollfd fds[2] {};
        fds[0].fd = this->m_wakeupPipe[0];
        fds[0].events = POLLIN;
        nfds_t nfds = 1;

        int timeoutMs = -1;
        if (!localPaused && collector->IsOpen())
        {
            fds[1].fd = collector->SocketFd();
            fds[1].events = POLLIN;
            nfds = 2;

            const qint64 nowMs = NetHelper::MonotonicMs();
            const qint64 elapsed = nowMs - lastEmitMs;
            timeoutMs = (elapsed >= INPROCESS_EMIT_MS) ? 0 : static_cast<int>(INPROCESS_EMIT_MS - elapsed);
        }

        const int rc = ::poll(fds, nfds, timeoutMs);
        if (rc < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }

        if (fds[0].revents & POLLIN)
        {
            char drain[64];
            while (::read(this->m_wakeupPipe[0], drain, sizeof(drain)) > 0)
            {
            }
        }

        if (this->m_threadStop.load(std::memory_order_acquire))
            break;

        if (!localPaused && nfds == 2 && (fds[1].revents & POLLIN))
            collector->ProcessPackets();

        if (!localPaused)
        {
            const qint64 nowMs = NetHelper::MonotonicMs();
            const qint64 elapsed = nowMs - lastEmitMs;
            if (elapsed >= INPROCESS_EMIT_MS)
            {
                QHash<pid_t, NetByteCounters> drained;
                collector->DrainAccumulated(drained);

                {
                    QMutexLocker locker(&this->m_accumulatorMutex);
                    for (auto it = drained.cbegin(); it != drained.cend(); ++it)
                    {
                        this->m_accumulatedDeltas[it.key()].RxBytes += it.value().RxBytes;
                        this->m_accumulatedDeltas[it.key()].TxBytes += it.value().TxBytes;
                    }
                    this->m_accumulatedElapsedMs += elapsed;
                    this->m_hasPendingElevatedFrame = true;
                }

                lastEmitMs = nowMs;
            }
        }
    }

    collector->Close();
}

void ProcessNetworkMonitor::clearElevatedAccumulator()
{
    QMutexLocker locker(&this->m_accumulatorMutex);
    this->m_accumulatedDeltas.clear();
    this->m_accumulatedElapsedMs = 0;
    this->m_hasPendingElevatedFrame = false;
}

void ProcessNetworkMonitor::drainHelperStdout()
{
    if (!this->m_helperProcess)
        return;

    this->m_stdoutBuffer.append(this->m_helperProcess->readAllStandardOutput());
    int nlPos = -1;
    while ((nlPos = this->m_stdoutBuffer.indexOf('\n')) >= 0)
    {
        const QString line = QString::fromUtf8(this->m_stdoutBuffer.left(nlPos));
        this->m_stdoutBuffer.remove(0, nlPos + 1);
        this->ParseHelperFrameLine(line);
    }
}

void ProcessNetworkMonitor::onHelperFinished(int exitCode, QProcess::ExitStatus exitStatus)
{
    this->drainHelperStdout();
    if (!this->m_stdoutBuffer.isEmpty())
    {
        const QString trailing = QString::fromUtf8(this->m_stdoutBuffer);
        this->m_stdoutBuffer.clear();
        this->ParseHelperFrameLine(trailing);
    }

    QProcess *proc = this->m_helperProcess;
    this->m_helperProcess = nullptr;
    if (proc)
    {
        proc->disconnect(this);
        proc->deleteLater();
    }

    const bool cancelled = (!this->m_sawReady && (exitCode == 126 || exitCode == 127) && exitStatus == QProcess::NormalExit);
    if (!this->m_stopRequested && !this->m_sawProtocolError && !cancelled
        && (exitStatus != QProcess::NormalExit || exitCode != 0))
    {
        const QString stderrText = QString::fromUtf8(this->m_stderrBuffer).trimmed();
        if (!stderrText.isEmpty())
            emit this->errorOccurred(tr("Elevated network helper exited unexpectedly (%1): %2").arg(exitCode).arg(stderrText));
        else
            emit this->errorOccurred(tr("Elevated network helper exited unexpectedly (code %1).").arg(exitCode));
    }

    this->clearElevatedAccumulator();
    this->m_stderrBuffer.clear();
    this->m_sawReady = false;
    this->m_sawProtocolError = false;
    this->m_stopRequested = false;
    this->m_inFrame = false;
    this->m_currentFrameElapsedMs = 0;
    this->m_currentFrameDeltas.clear();

    this->setState(ElevationState::Unprivileged);
}
