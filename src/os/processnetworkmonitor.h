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

#ifndef OS_PROCESSNETWORKMONITOR_H
#define OS_PROCESSNETWORKMONITOR_H

#include "nethelper.h"
#include "process.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QProcess>
#include <QString>

#include <atomic>
#include <memory>
#include <sys/types.h>
#include <thread>

namespace OS
{
    class ProcessNetworkMonitor : public QObject
    {
        Q_OBJECT

        public:
            enum class ElevationState
            {
                Unprivileged = 0,
                Starting = 1,
                Active = 2
            };

            struct NetByteDelta
            {
                quint64 RxBytes { 0 };
                quint64 TxBytes { 0 };
            };

            explicit ProcessNetworkMonitor(QObject *parent = nullptr);
            ~ProcessNetworkMonitor() override;

            ElevationState GetState() const;
            bool IsElevatedActive() const;

            void StartElevated();
            void EnsureInProcessStarted();
            void StopElevated();
            void SetPaused(bool paused);

            bool ParseHelperFrameLine(const QString &line);
            bool TryConsumeElevatedSample(QHash<pid_t, NetByteDelta> &outDeltas, qint64 &outElapsedMs);

            void SampleUnprivileged(QList<Process> &processes, bool isSuperuser, uid_t effectiveUid);
            void FlushUnprivilegedState();

        signals:
            void stateChanged(OS::ProcessNetworkMonitor::ElevationState state);
            void errorOccurred(const QString &message);

        private:
            struct UnprivilegedRateCacheEntry
            {
                double RxBps            { 0.0 };
                double TxBps            { 0.0 };
                bool   RatesAvailable   { false };
                bool   PermissionDenied { false };
            };

            std::atomic<int>                               m_state { static_cast<int>(ElevationState::Unprivileged) };
            bool                                           m_paused { false };

            // Out-of-process pkexec helper state (owner thread only)
            QProcess                                      *m_helperProcess { nullptr };
            QByteArray                                     m_stdoutBuffer;
            QByteArray                                     m_stderrBuffer;
            bool                                           m_sawReady { false };
            bool                                           m_sawProtocolError { false };
            bool                                           m_stopRequested { false };

            // Text frame parser state
            bool                                           m_inFrame { false };
            qint64                                         m_currentFrameElapsedMs { 0 };
            QHash<pid_t, NetByteDelta>                     m_currentFrameDeltas;

            // In-process superuser collector thread state
            std::thread                                    m_inProcessThread;
            int                                            m_wakeupPipe[2] { -1, -1 };
            std::atomic<bool>                              m_threadStop { false };
            std::atomic<bool>                              m_threadPaused { false };
            std::atomic<bool>                              m_inProcessFailed { false };

            // Shared elevated byte accumulator
            QMutex                                         m_accumulatorMutex;
            QHash<pid_t, NetByteDelta>                     m_accumulatedDeltas;
            qint64                                         m_accumulatedElapsedMs { 0 };
            bool                                           m_hasPendingElevatedFrame { false };

            // Unprivileged netlink TCP sampler state (worker thread)
            QMutex                                         m_unprivilegedMutex;
            QHash<quint64, NetHelper::TcpSocketCounters>   m_prevTcpCounters;
            QHash<Process::Identity, UnprivilegedRateCacheEntry> m_prevProcNetRates;
            QElapsedTimer                                  m_unprivilegedTimer;
            bool                                           m_hasPrevUnprivileged { false };

            void setState(ElevationState next);
            void startInProcess(bool emitErrorOnFailure);
            void stopInProcess();
            void inProcessThreadLoop(std::unique_ptr<NetHelperCollector> collector);
            void clearElevatedAccumulator();
            void drainHelperStdout();
            void onHelperFinished(int exitCode, QProcess::ExitStatus exitStatus);
    };
} // namespace OS

Q_DECLARE_METATYPE(OS::ProcessNetworkMonitor::ElevationState)

#endif // OS_PROCESSNETWORKMONITOR_H
