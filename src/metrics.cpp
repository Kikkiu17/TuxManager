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

#include "metrics.h"
#include "configuration.h"

#include <QObject>
#include <QTimer>

CPU *Metrics::GetCPU()
{
    static CPU instance;
    return &instance;
}

GPU *Metrics::GetGPU()
{
    static GPU instance;
    return &instance;
}

NPU *Metrics::GetNPU()
{
    static NPU instance;
    return &instance;
}

Battery *Metrics::GetBattery()
{
    static Battery instance;
    return &instance;
}

Network *Metrics::GetNetwork()
{
    static Network instance;
    return &instance;
}

Memory *Metrics::GetMemory()
{
    static Memory instance;
    return &instance;
}

Swap *Metrics::GetSwap()
{
    static Swap instance;
    return &instance;
}

Storage *Metrics::GetStorage()
{
    static Storage instance;
    return &instance;
}

Kernel *Metrics::GetKernel()
{
    static Kernel instance;
    return &instance;
}

Metrics *Metrics::Get()
{
    static Metrics instance(nullptr);
    return &instance;
}

Metrics::Metrics(QObject *parent) : QObject(parent)
{
    this->m_timer = new QTimer(this);
    connect(this->m_timer, &QTimer::timeout, this, &Metrics::onTimer);
    this->m_intervalMs = qMax(100, CFG->RefreshRateMs);
    this->m_timer->setInterval(this->m_intervalMs);

    // Prime baselines — first real sample will have valid deltas.
    this->sampleNow();

    if (this->m_samplingActive)
        this->m_timer->start(this->m_intervalMs);
}

void Metrics::SetInterval(int ms)
{
    this->m_intervalMs = qMax(100, ms);
    this->m_timer->setInterval(this->m_intervalMs);
}

void Metrics::SetActive(bool active)
{
    if (this->m_active == active)
        return;

    const bool wasSampling = this->m_samplingActive;
    this->m_active = active;
    this->updateSamplingState(active && !wasSampling);

    if (active && wasSampling)
    {
        if (this->m_pendingSwapDevicesChanged)
        {
            this->m_pendingSwapDevicesChanged = false;
            emit this->swapDevicesChanged();
        }
        emit this->updated();
    }
}

void Metrics::SetBackgroundLogging(bool enabled)
{
    if (this->m_backgroundLogging == enabled)
        return;

    this->m_backgroundLogging = enabled;
    this->updateSamplingState(false);
}

void Metrics::updateSamplingState(bool immediateSample)
{
    const bool shouldSample = this->m_active || this->m_backgroundLogging;
    if (shouldSample == this->m_samplingActive)
        return;

    this->m_samplingActive = shouldSample;
    if (shouldSample)
    {
        if (immediateSample)
        {
            // Defer sampling to the next event loop turn so the tab switch UI transition
            // completes instantaneously without waiting for hardware metric queries.
            QTimer::singleShot(0, this, [this]()
            {
                if (this->m_samplingActive)
                    this->sample();
            });
        }
        this->m_timer->start(this->m_intervalMs);
    }
    else
    {
        this->m_timer->stop();
    }
}

void Metrics::onTimer()
{
    if (!this->m_samplingActive || CFG->RefreshPaused)
        return;

    this->sample();
}

void Metrics::sample()
{
    if (CFG->RefreshPaused)
        return;

    const bool swapDevicesChanged = this->sampleNow();

    if (!this->m_active)
    {
        if (swapDevicesChanged)
            this->m_pendingSwapDevicesChanged = true;
        return;
    }

    const bool notifySwapDevicesChanged = swapDevicesChanged || this->m_pendingSwapDevicesChanged;
    this->m_pendingSwapDevicesChanged = false;

    if (notifySwapDevicesChanged)
        emit this->swapDevicesChanged();

    emit this->updated();
}

bool Metrics::sampleNow()
{
    bool swapDevicesChanged = false;

    if (this->m_cpuSamplingEnabled)
        Metrics::GetCPU()->Sample();
    if (this->m_memorySamplingEnabled)
        Metrics::GetMemory()->Sample();
    if (this->m_swapSamplingEnabled)
        Metrics::GetSwap()->Sample(swapDevicesChanged);
    if (this->m_diskSamplingEnabled)
        Metrics::GetStorage()->Sample();
    if (this->m_networkSamplingEnabled)
        Metrics::GetNetwork()->Sample();
    if (this->m_gpuSamplingEnabled)
        Metrics::GetGPU()->Sample();
    if (this->m_npuSamplingEnabled)
        Metrics::GetNPU()->Sample();
    if (this->m_batterySamplingEnabled)
        Metrics::GetBattery()->Sample();
    if (this->m_processStatsEnabled)
        Metrics::GetKernel()->Sample();

    return swapDevicesChanged;
}
