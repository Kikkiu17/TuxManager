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

#include "mainwindow.h"
#include "ui_mainwindow.h"
#include "configuration.h"
#include "updater.h"

#include <QGuiApplication>
#include <QScreen>
#include <QTimer>

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent)
    , ui(new Ui::MainWindow)
    , m_processRefreshService(new OS::ProcessRefreshService(this))
    , m_processesWidget(new ProcessesWidget(this->m_processRefreshService, this))
    , m_performanceWidget(new PerformanceWidget(this))
    , m_usersWidget(new UsersWidget(this->m_processRefreshService, this))
    , m_servicesWidget(new ServicesWidget(this))
    , m_sensorsWidget(new SensorsWidget(this))
    , m_settingsWidget(new SettingsWidget(this->m_performanceWidget, this->m_processesWidget, this))
{
    this->ui->setupUi(this);

    if (CFG->IsSuperuser)
    {
        // Make user aware of this
        this->setWindowTitle(this->windowTitle() + tr(" (superuser)"));
    }

    this->ui->processesLayout->addWidget(this->m_processesWidget);
    this->ui->performanceLayout->addWidget(this->m_performanceWidget);
    this->ui->usersLayout->addWidget(this->m_usersWidget);
    this->ui->servicesLayout->addWidget(this->m_servicesWidget);
    this->ui->sensorsLayout->addWidget(this->m_sensorsWidget);
    this->ui->settingsLayout->addWidget(this->m_settingsWidget);

    // Restore previous window layout
    bool geometryRestored = false;
    if (!CFG->WindowGeometry.isEmpty())
        geometryRestored = this->restoreGeometry(CFG->WindowGeometry);
    if (!CFG->WindowState.isEmpty())
        this->restoreState(CFG->WindowState);

    // Clamp restored/default window geometry inside the available screen area.
    if (!this->isMaximized() && !this->isFullScreen())
    {
        QScreen *screen = geometryRestored
                          ? QGuiApplication::screenAt(this->frameGeometry().center())
                          : nullptr;
        if (!screen)
            screen = QGuiApplication::primaryScreen();

        if (screen)
        {
            const QRect available = screen->availableGeometry();
            const QSize maxSize(qMax(1, available.width() * 9 / 10),
                                qMax(1, available.height() * 9 / 10));
            const QSize boundedSize = this->size().boundedTo(maxSize);
            const bool sizeChanged = (boundedSize != this->size());
            if (sizeChanged)
                this->resize(boundedSize);

            if (!geometryRestored || sizeChanged || !available.contains(this->frameGeometry()))
            {
                this->move(available.left() + (available.width() - this->width()) / 2,
                           available.top() + (available.height() - this->height()) / 2);
            }
        }
    }

    this->ui->tabWidget->setCurrentIndex(qBound(0, CFG->ActiveTab, this->ui->tabWidget->count() - 1));
    this->updateTabActivity(this->ui->tabWidget->currentIndex());

    // Keep ActiveTab in sync as the user switches tabs
    connect(this->ui->tabWidget, &QTabWidget::currentChanged, this, [this](int index)
    {
        CFG->ActiveTab = index;
        this->updateTabActivity(index);
    });

    connect(this->m_usersWidget, &UsersWidget::goToProcessRequested, this, [this](pid_t pid)
    {
        this->ui->tabWidget->setCurrentIndex(0);
        this->m_processesWidget->ClearSearchFilter();
        this->m_processesWidget->SelectProcessByPid(pid);
    });

    QTimer::singleShot(2500, this, [this]()
    {
        Updater::instance()->CheckOnStartup(this);
    });
}

MainWindow::~MainWindow()
{
    delete this->ui;
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    CFG->WindowGeometry = this->saveGeometry();
    CFG->WindowState    = this->saveState();
    CFG->Save();
    QMainWindow::closeEvent(event);
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
    if (this->m_performanceWidget)
    {
        this->m_performanceWidget->updateResponsiveLayout(
            this->m_performanceWidget->width(),
            this->m_performanceWidget->height()
        );
    }
}

void MainWindow::showEvent(QShowEvent *event)
{
    QMainWindow::showEvent(event);
    if (this->m_performanceWidget)
    {
        this->m_performanceWidget->updateResponsiveLayout(
            this->m_performanceWidget->width(),
            this->m_performanceWidget->height()
        );
    }
}

void MainWindow::updateTabActivity(int index)
{
    // Tabs: 0=Processes, 1=Performance, 2=Users, 3=Services, 4=Sensors, 5=Settings
    this->m_processesWidget->SetActive(index == 0);
    this->m_performanceWidget->SetActive(index == 1);
    this->m_usersWidget->SetActive(index == 2);
    this->m_servicesWidget->SetActive(index == 3);
    this->m_sensorsWidget->SetActive(index == 4);

    if (index == 5 && this->m_settingsWidget)
        this->m_settingsWidget->RefreshFromConfig();

    if (index == 1 && this->m_performanceWidget)
    {
        this->m_performanceWidget->updateResponsiveLayout(
            this->m_performanceWidget->width(),
            this->m_performanceWidget->height()
        );
    }
}
