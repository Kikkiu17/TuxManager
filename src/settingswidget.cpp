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

#include "settingswidget.h"

#include "aboutdialog.h"
#include "configuration.h"
#include "metrics.h"
#include "misc.h"
#include "performancewidget.h"
#include "processeswidget.h"
#include "updater.h"

#include <QCheckBox>
#include <QComboBox>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QThread>
#include <QVBoxLayout>
#include <QVariant>

namespace
{
    QFormLayout *createGroupFormLayout(QGroupBox *group)
    {
        auto *layout = new QFormLayout(group);
        layout->setFieldGrowthPolicy(QFormLayout::FieldsStayAtSizeHint);
        layout->setContentsMargins(14, 12, 14, 12);
        layout->setHorizontalSpacing(14);
        layout->setVerticalSpacing(8);
        return layout;
    }

    QComboBox *makeComboBox(QWidget *parent, const QString &object_name)
    {
        auto *combo = new QComboBox(parent);
        combo->setObjectName(object_name);
        return combo;
    }

    QCheckBox *makeCheckBox(QWidget *parent, const QString &object_name, const QString &text)
    {
        auto *check_box = new QCheckBox(text, parent);
        check_box->setObjectName(object_name);
        return check_box;
    }

    QPushButton *makeButton(QWidget *parent, const QString &object_name, const QString &text)
    {
        auto *button = new QPushButton(text, parent);
        button->setObjectName(object_name);
        return button;
    }

    QWidget *createButtonRow(QWidget *parent, std::initializer_list<QPushButton *> buttons)
    {
        auto *row = new QWidget(parent);
        auto *layout = new QHBoxLayout(row);
        layout->setContentsMargins(0, 4, 0, 0);
        layout->setSpacing(8);
        for (QPushButton *button : buttons)
            layout->addWidget(button);
        layout->addStretch(1);
        return row;
    }

    void setCheckBoxCheckedBlocked(QCheckBox *check_box, bool checked)
    {
        if (!check_box)
            return;
        const QSignalBlocker blocker(check_box);
        check_box->setChecked(checked);
    }

    void setComboDataBlocked(QComboBox *combo, const QVariant &data)
    {
        if (!combo)
            return;
        const QSignalBlocker blocker(combo);
        const int idx = combo->findData(data);
        if (idx >= 0)
            combo->setCurrentIndex(idx);
    }
}

SettingsWidget::SettingsWidget(PerformanceWidget *performanceWidget,
                               ProcessesWidget *processesWidget,
                               QWidget *parent)
    : QWidget(parent)
    , m_performanceWidget(performanceWidget)
    , m_processesWidget(processesWidget)
{
    this->setupUi();
    this->RefreshFromConfig();
}

void SettingsWidget::setupUi()
{
    auto *outer_layout = new QVBoxLayout(this);
    outer_layout->setContentsMargins(0, 0, 0, 0);
    outer_layout->setSpacing(0);

    auto *scroll_area = new QScrollArea(this);
    scroll_area->setFrameShape(QFrame::NoFrame);
    scroll_area->setWidgetResizable(true);
    outer_layout->addWidget(scroll_area);

    auto *scroll_content = new QWidget(scroll_area);
    auto *content_layout = new QVBoxLayout(scroll_content);
    content_layout->setContentsMargins(16, 14, 16, 16);
    content_layout->setSpacing(12);

    QGroupBox *general_group = this->createGeneralGroup(scroll_content);
    QGroupBox *performance_group = this->createPerformanceGroup(scroll_content);
    QGroupBox *processes_group = this->createProcessesGroup(scroll_content);

    general_group->setMaximumWidth(740);
    performance_group->setMaximumWidth(740);
    processes_group->setMaximumWidth(740);

    content_layout->addWidget(general_group);
    content_layout->addWidget(performance_group);
    content_layout->addWidget(processes_group);
    content_layout->addStretch(1);

    scroll_area->setWidget(scroll_content);
}

QGroupBox *SettingsWidget::createGeneralGroup(QWidget *parent)
{
    auto *group = new QGroupBox(tr("General"), parent);
    QFormLayout *form = createGroupFormLayout(group);

    this->m_refreshIntervalCombo = makeComboBox(group, QStringLiteral("refreshIntervalCombo"));
    QVector<int> refresh_intervals = CFG->RefreshRateAvailableIntervals;
    if (refresh_intervals.isEmpty())
        refresh_intervals.append(CFG->RefreshRateMs);
    for (int ms : refresh_intervals)
        this->m_refreshIntervalCombo->addItem(Misc::SimplifyTimeMS(ms), ms);
    form->addRow(tr("Refresh interval:"), this->m_refreshIntervalCombo);

    connect(this->m_refreshIntervalCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int)
    {
        const int ms = this->m_refreshIntervalCombo->currentData().toInt();
        if (ms <= 0)
            return;

        CFG->RefreshRateMs = ms;
        CFG->Save();
        Metrics::Get()->SetInterval(ms);
    });

    this->m_pauseUpdatesCheckBox = makeCheckBox(group,
                                                QStringLiteral("pauseUpdatesCheckBox"),
                                                tr("Pause updates"));
    form->addRow(this->m_pauseUpdatesCheckBox);

    connect(this->m_pauseUpdatesCheckBox, &QCheckBox::toggled, this, [](bool checked)
    {
        CFG->RefreshPaused = checked;
        CFG->Save();
    });

    this->m_autoCheckUpdatesCheckBox = makeCheckBox(group,
                                                    QStringLiteral("autoCheckUpdatesCheckBox"),
                                                    tr("Automatically check for updates on startup"));
    form->addRow(this->m_autoCheckUpdatesCheckBox);

    connect(this->m_autoCheckUpdatesCheckBox, &QCheckBox::toggled, this, [](bool checked)
    {
        CFG->AutoCheckUpdates = checked;
        CFG->Save();
    });

    QPushButton *check_updates_button = makeButton(group,
                                                   QStringLiteral("checkUpdatesButton"),
                                                   tr("Check for updates now"));
    QPushButton *about_button = makeButton(group,
                                           QStringLiteral("aboutButton"),
                                           tr("About TuxManager"));
    form->addRow(createButtonRow(group, { check_updates_button, about_button }));

    connect(check_updates_button, &QPushButton::clicked, this, [this]()
    {
        Updater::instance()->CheckForUpdates(true, this);
    });

    connect(about_button, &QPushButton::clicked, this, [this]()
    {
        AboutDialog dialog(this);
        dialog.exec();
        this->RefreshFromConfig();
    });

    return group;
}

QGroupBox *SettingsWidget::createPerformanceGroup(QWidget *parent)
{
    auto *group = new QGroupBox(tr("Performance"), parent);
    QFormLayout *form = createGroupFormLayout(group);

    this->m_backgroundLoggingCheckBox = makeCheckBox(group,
                                                     QStringLiteral("backgroundLoggingCheckBox"),
                                                     tr("Keep logging graphs in background when switching tabs"));
    this->m_backgroundLoggingCheckBox->setToolTip(
        tr("Keep sampling performance metrics while viewing other tabs so graph history stays continuous. "
           "Uses slightly more CPU in the background."));
    form->addRow(this->m_backgroundLoggingCheckBox);

    connect(this->m_backgroundLoggingCheckBox, &QCheckBox::toggled, this, [this](bool checked)
    {
        CFG->PerfBackgroundLogging = checked;
        CFG->Save();
        if (this->m_performanceWidget)
            this->m_performanceWidget->ApplyBackgroundLogging();
    });

    this->m_graphWindowCombo = makeComboBox(group, QStringLiteral("graphWindowCombo"));
    QVector<int> window_intervals = CFG->DataWindowAvailableIntervals;
    if (window_intervals.isEmpty())
        window_intervals.append(CFG->PerfGraphWindowSec);
    for (int sec : window_intervals)
        this->m_graphWindowCombo->addItem(Misc::SimplifyTime(sec), sec);
    form->addRow(tr("Graph time window:"), this->m_graphWindowCombo);

    connect(this->m_graphWindowCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int)
    {
        const int sec = this->m_graphWindowCombo->currentData().toInt();
        if (sec <= 0)
            return;

        CFG->PerfGraphWindowSec = sec;
        CFG->Save();
        if (this->m_performanceWidget)
            this->m_performanceWidget->applyGraphWindowSeconds();
    });

    this->m_networkUnitsCombo = makeComboBox(group, QStringLiteral("networkUnitsCombo"));
    this->m_networkUnitsCombo->addItem(tr("Bits (Mb/s)"), true);
    this->m_networkUnitsCombo->addItem(tr("Bytes (MB/s)"), false);
    form->addRow(tr("Network units:"), this->m_networkUnitsCombo);

    connect(this->m_networkUnitsCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int)
    {
        const bool use_bits = this->m_networkUnitsCombo->currentData().toBool();
        CFG->PerfNetworkUseBits = use_bits;
        CFG->Save();
        if (this->m_performanceWidget)
            this->m_performanceWidget->ApplyNetworkUnitMode();
        if (this->m_processesWidget)
            this->m_processesWidget->SetNetworkUseBits(use_bits);
    });

    this->m_sidePanelGridCheckBox = makeCheckBox(group,
                                                 QStringLiteral("sidePanelGridCheckBox"),
                                                 tr("Show grid in side panel"));
    form->addRow(this->m_sidePanelGridCheckBox);

    connect(this->m_sidePanelGridCheckBox, &QCheckBox::toggled, this, [this](bool checked)
    {
        CFG->SidePanelGridEnabled = checked;
        CFG->Save();
        if (this->m_performanceWidget)
            this->m_performanceWidget->ApplySidePanelGridEnabled();
    });

    this->m_hideVirtualNetworksCheckBox = makeCheckBox(group,
                                                       QStringLiteral("hideVirtualNetworksCheckBox"),
                                                       tr("Hide virtual network interfaces"));
    form->addRow(this->m_hideVirtualNetworksCheckBox);

    connect(this->m_hideVirtualNetworksCheckBox, &QCheckBox::toggled, this, [this](bool checked)
    {
        CFG->PerfHideVirtualNetworks = checked;
        CFG->Save();
        if (this->m_performanceWidget)
        {
            this->m_performanceWidget->applyPanelVisibility();
            this->m_performanceWidget->updateSamplingPolicy();
        }
    });

    this->m_cpuKernelTimesCheckBox = makeCheckBox(group,
                                                  QStringLiteral("cpuKernelTimesCheckBox"),
                                                  tr("Show kernel times on CPU graph"));
    form->addRow(this->m_cpuKernelTimesCheckBox);

    connect(this->m_cpuKernelTimesCheckBox, &QCheckBox::toggled, this, [this](bool checked)
    {
        if (this->m_performanceWidget)
            this->m_performanceWidget->ApplyCpuShowKernelTimes(checked);
        else
            CFG->CpuShowKernelTimes = checked;
        CFG->Save();
    });

    QPushButton *customize_order_button = makeButton(group,
                                                     QStringLiteral("customizeOrderButton"),
                                                     tr("Customize side panel order..."));
    QPushButton *customize_colors_button = makeButton(group,
                                                      QStringLiteral("customizeColorsButton"),
                                                      tr("Customize colors..."));
    form->addRow(createButtonRow(group, { customize_order_button, customize_colors_button }));

    connect(customize_order_button, &QPushButton::clicked, this, [this]()
    {
        if (this->m_performanceWidget)
            this->m_performanceWidget->OpenSidePanelOrderDialog(this);
    });

    connect(customize_colors_button, &QPushButton::clicked, this, [this]()
    {
        if (this->m_performanceWidget)
            this->m_performanceWidget->OpenColorSchemeDialog(this);
    });

    return group;
}

QGroupBox *SettingsWidget::createProcessesGroup(QWidget *parent)
{
    auto *group = new QGroupBox(tr("Processes"), parent);
    QFormLayout *form = createGroupFormLayout(group);

    this->m_viewModeCombo = makeComboBox(group, QStringLiteral("viewModeCombo"));
    this->m_viewModeCombo->addItem(tr("Group by application"), 0);
    this->m_viewModeCombo->addItem(tr("Table view (flat)"), 1);
    this->m_viewModeCombo->addItem(tr("Tree view (process tree)"), 2);
    form->addRow(tr("View mode:"), this->m_viewModeCombo);

    connect(this->m_viewModeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int)
    {
        const int mode = this->m_viewModeCombo->currentData().toInt();
        if (this->m_processesWidget)
        {
            this->m_processesWidget->SetViewMode(static_cast<ProcessesWidget::ViewMode>(mode));
        }
        else
        {
            CFG->ProcessViewMode = mode;
            CFG->ProcessTreeView = (mode != static_cast<int>(ProcessesWidget::ViewMode::Table));
        }
        CFG->Save();
    });

    const int logical_cpus = this->m_processesWidget
                             ? qMax(1, this->m_processesWidget->LogicalCpuCount())
                             : qMax(1, QThread::idealThreadCount());
    this->m_cpuPerCoreCombo = makeComboBox(group, QStringLiteral("cpuPerCoreCombo"));
    this->m_cpuPerCoreCombo->addItem(tr("All cores (100%)"), false);
    this->m_cpuPerCoreCombo->addItem(tr("Per core (%1%)").arg(100 * logical_cpus), true);
    form->addRow(tr("CPU usage:"), this->m_cpuPerCoreCombo);

    connect(this->m_cpuPerCoreCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int)
    {
        const bool per_core = this->m_cpuPerCoreCombo->currentData().toBool();
        if (this->m_processesWidget)
            this->m_processesWidget->SetCpuPerCore(per_core);
        else
            CFG->ProcessCpuPerCore = per_core;
        CFG->Save();
    });

    this->m_showKernelTasksCheckBox = makeCheckBox(group,
                                                   QStringLiteral("showKernelTasksCheckBox"),
                                                   tr("Show kernel threads"));
    form->addRow(this->m_showKernelTasksCheckBox);

    connect(this->m_showKernelTasksCheckBox, &QCheckBox::toggled, this, [this](bool checked)
    {
        if (this->m_processesWidget)
            this->m_processesWidget->SetShowKernelTasks(checked);
        else
            CFG->ShowKernelTasks = checked;
        CFG->Save();
    });

    this->m_showOtherUsersCheckBox = makeCheckBox(group,
                                                  QStringLiteral("showOtherUsersCheckBox"),
                                                  tr("Show other users' processes"));
    form->addRow(this->m_showOtherUsersCheckBox);

    connect(this->m_showOtherUsersCheckBox, &QCheckBox::toggled, this, [this](bool checked)
    {
        if (this->m_processesWidget)
            this->m_processesWidget->SetShowOtherUsersProcesses(checked);
        else
            CFG->ShowOtherUsersProcs = checked;
        CFG->Save();
    });

    this->m_showIconsCheckBox = makeCheckBox(group,
                                             QStringLiteral("showIconsCheckBox"),
                                             tr("Show application icons"));
    form->addRow(this->m_showIconsCheckBox);

    connect(this->m_showIconsCheckBox, &QCheckBox::toggled, this, [this](bool checked)
    {
        if (this->m_processesWidget)
            this->m_processesWidget->SetShowIcons(checked);
        else
            CFG->ShowProcessIcons = checked;
        CFG->Save();
    });

    return group;
}

void SettingsWidget::RefreshFromConfig()
{
    setComboDataBlocked(this->m_refreshIntervalCombo, CFG->RefreshRateMs);
    setCheckBoxCheckedBlocked(this->m_pauseUpdatesCheckBox, CFG->RefreshPaused);
    setCheckBoxCheckedBlocked(this->m_autoCheckUpdatesCheckBox, CFG->AutoCheckUpdates);

    setCheckBoxCheckedBlocked(this->m_backgroundLoggingCheckBox, CFG->PerfBackgroundLogging);
    setComboDataBlocked(this->m_graphWindowCombo, CFG->PerfGraphWindowSec);
    setComboDataBlocked(this->m_networkUnitsCombo, CFG->PerfNetworkUseBits);
    setCheckBoxCheckedBlocked(this->m_sidePanelGridCheckBox, CFG->SidePanelGridEnabled);
    setCheckBoxCheckedBlocked(this->m_hideVirtualNetworksCheckBox, CFG->PerfHideVirtualNetworks);
    setCheckBoxCheckedBlocked(this->m_cpuKernelTimesCheckBox, CFG->CpuShowKernelTimes);

    setComboDataBlocked(this->m_viewModeCombo, CFG->ProcessViewMode);
    setComboDataBlocked(this->m_cpuPerCoreCombo, CFG->ProcessCpuPerCore);
    setCheckBoxCheckedBlocked(this->m_showKernelTasksCheckBox, CFG->ShowKernelTasks);
    setCheckBoxCheckedBlocked(this->m_showOtherUsersCheckBox, CFG->ShowOtherUsersProcs);
    setCheckBoxCheckedBlocked(this->m_showIconsCheckBox, CFG->ShowProcessIcons);
}
