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

#ifndef SETTINGSWIDGET_H
#define SETTINGSWIDGET_H

#include <QWidget>

class PerformanceWidget;
class ProcessesWidget;
class QCheckBox;
class QComboBox;
class QGroupBox;

class SettingsWidget : public QWidget
{
    Q_OBJECT

    public:
        explicit SettingsWidget(PerformanceWidget *performanceWidget,
                                ProcessesWidget *processesWidget,
                                QWidget *parent = nullptr);
        ~SettingsWidget() override = default;

        void RefreshFromConfig();

    private:
        void setupUi();
        QGroupBox *createGeneralGroup(QWidget *parent);
        QGroupBox *createPerformanceGroup(QWidget *parent);
        QGroupBox *createProcessesGroup(QWidget *parent);

        PerformanceWidget *m_performanceWidget { nullptr };
        ProcessesWidget   *m_processesWidget { nullptr };

        QComboBox *m_refreshIntervalCombo { nullptr };
        QCheckBox *m_pauseUpdatesCheckBox { nullptr };
        QCheckBox *m_autoCheckUpdatesCheckBox { nullptr };

        QCheckBox *m_backgroundLoggingCheckBox { nullptr };
        QComboBox *m_graphWindowCombo { nullptr };
        QComboBox *m_networkUnitsCombo { nullptr };
        QCheckBox *m_sidePanelGridCheckBox { nullptr };
        QCheckBox *m_hideVirtualNetworksCheckBox { nullptr };
        QCheckBox *m_cpuKernelTimesCheckBox { nullptr };

        QComboBox *m_viewModeCombo { nullptr };
        QComboBox *m_cpuPerCoreCombo { nullptr };
        QCheckBox *m_showKernelTasksCheckBox { nullptr };
        QCheckBox *m_showOtherUsersCheckBox { nullptr };
        QCheckBox *m_showIconsCheckBox { nullptr };
};

#endif // SETTINGSWIDGET_H
