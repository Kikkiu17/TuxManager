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

#include "processeswidget.h"
#include "os/processhelper.h"
#include "configuration.h"
#include "globals.h"
#include "logger.h"
#include "runtaskdialog.h"
#include "ui_processeswidget.h"
#include "ui/uihelper.h"

#include <QAction>
#include <QActionGroup>
#include <QClipboard>
#include <QComboBox>
#include <QGuiApplication>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QProcess>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSortFilterProxyModel>
#include <QStandardPaths>
#include <QStyle>
#include <QToolButton>
#include <QTreeView>
#include <QVBoxLayout>
#include <QFileInfo>
#include <QMetaObject>

#include <algorithm>
#include <functional>
#include <signal.h>
#include <unistd.h>

ProcessesWidget::ProcessesWidget(OS::ProcessRefreshService *processRefreshService, QWidget *parent)
    : QWidget(parent)
    , ui(new Ui::ProcessesWidget)
    , m_model(new OS::ProcessModel(this))
    , m_treeModel(new OS::ProcessTreeModel(this))
    , m_proxy(new OS::ProcessFilterProxy(this))
    , m_treeProxy(new QSortFilterProxyModel(this))
    , m_refreshTimer(new QTimer(this))
    , m_processRefreshService(processRefreshService)
    , m_lastNetworkUseBits(CFG->PerfNetworkUseBits)
{
    this->ui->setupUi(this);

    this->setupTable();

    connect(this->ui->searchEdit, &QLineEdit::textChanged, this, [this](const QString &text)
    {
        this->m_proxy->setFilterFixedString(text);
        this->m_treeProxy->setFilterFixedString(text);
        this->updateStatusBar();
    });
    connect(this->ui->runNewTaskButton, &QPushButton::clicked, this, &ProcessesWidget::runNewTask);
    connect(this->ui->openTerminalButton, &QPushButton::clicked, this, &ProcessesWidget::openTerminal);
    connect(this->m_refreshTimer, &QTimer::timeout, this, &ProcessesWidget::onTimerTick);
    if (this->m_processRefreshService)
        connect(this->m_processRefreshService, &OS::ProcessRefreshService::snapshotReady, this, &ProcessesWidget::onRefreshFinished);

    // Update status bar whenever the proxy's visible row count changes
    // (model reset after refresh, or filter toggle)
    connect(this->m_proxy, &QAbstractItemModel::modelReset, this, &ProcessesWidget::updateStatusBar);
    connect(this->m_proxy, &QAbstractItemModel::rowsInserted, this, &ProcessesWidget::updateStatusBar);
    connect(this->m_proxy, &QAbstractItemModel::rowsRemoved, this, &ProcessesWidget::updateStatusBar);
    connect(this->m_treeProxy, &QAbstractItemModel::modelReset, this, &ProcessesWidget::updateStatusBar);
    connect(this->m_treeProxy, &QAbstractItemModel::rowsInserted, this, &ProcessesWidget::updateStatusBar);
    connect(this->m_treeProxy, &QAbstractItemModel::rowsRemoved, this, &ProcessesWidget::updateStatusBar);

    // MainWindow controls active/inactive state based on current top tab.
}

ProcessesWidget::~ProcessesWidget()
{
    if (this->m_processRefreshService)
        this->m_processRefreshService->StopElevatedNetworkMonitor();
    delete this->ui;
}

void ProcessesWidget::ClearSearchFilter()
{
    this->ui->searchEdit->clear();
}

bool ProcessesWidget::SelectProcessByPid(pid_t pid)
{
    const bool found = (this->m_viewMode != ViewMode::Table)
                       ? this->selectProcessInTree(pid)
                       : this->selectProcessInTable(pid);
    if (found)
    {
        this->m_pendingSelectPid = 0;
        return true;
    }

    if (this->m_refreshInFlight && pid > 0)
        this->m_pendingSelectPid = pid;
    return false;
}

bool ProcessesWidget::selectProcessInTable(pid_t pid)
{
    if (pid <= 0)
        return false;

    for (int row = 0; row < this->m_model->rowCount(); ++row)
    {
        const QModelIndex sourceIdx = this->m_model->index(row, OS::ProcessModel::ColPid);
        if (!sourceIdx.isValid())
            continue;
        if (static_cast<pid_t>(this->m_model->data(sourceIdx, Qt::UserRole).toLongLong()) != pid)
            continue;

        const QModelIndex proxyIdx = this->m_proxy->mapFromSource(sourceIdx);
        if (!proxyIdx.isValid())
            return false;

        QItemSelectionModel *selectionModel = this->ui->tableView->selectionModel();
        if (!selectionModel)
            return false;

        selectionModel->clearSelection();
        selectionModel->select(proxyIdx, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        selectionModel->setCurrentIndex(proxyIdx, QItemSelectionModel::NoUpdate);
        this->ui->tableView->scrollTo(proxyIdx, QAbstractItemView::PositionAtCenter);
        return true;
    }

    return false;
}

bool ProcessesWidget::selectProcessInTree(pid_t pid)
{
    if (pid <= 0)
        return false;

    const QModelIndex sourceIdx = this->m_treeModel->IndexForPid(pid);
    if (!sourceIdx.isValid())
        return false;

    const QModelIndex proxyIdx = this->m_treeProxy->mapFromSource(sourceIdx);
    if (!proxyIdx.isValid())
        return false;

    QItemSelectionModel *selectionModel = this->m_treeView->selectionModel();
    if (!selectionModel)
        return false;

    QList<QModelIndex> ancestors;
    for (QModelIndex anc = proxyIdx.parent(); anc.isValid(); anc = anc.parent())
        ancestors.prepend(anc);
    for (const QModelIndex &anc : ancestors)
        this->m_treeView->expand(anc);

    selectionModel->clearSelection();
    selectionModel->select(proxyIdx, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
    selectionModel->setCurrentIndex(proxyIdx, QItemSelectionModel::NoUpdate);
    this->m_treeView->scrollTo(proxyIdx, QAbstractItemView::PositionAtCenter);
    return true;
}

// ── Private setup ─────────────────────────────────────────────────────────────

void ProcessesWidget::setupTable()
{
    static constexpr int PROCESS_COLUMN_SCHEMA_VERSION = 5;
    const int savedProcessColumnSchemaVersion = CFG->ProcessColumnSchemaVersion;
    const bool resetProcessHeaderState = savedProcessColumnSchemaVersion < 5;
    const bool migrateProcessNameFirstLayout = resetProcessHeaderState || (savedProcessColumnSchemaVersion < 3);
    if (savedProcessColumnSchemaVersion < 1 && CFG->ProcessListSortColumn > 6)
        CFG->ProcessListSortColumn += 3;
    if (savedProcessColumnSchemaVersion < 4 && CFG->ProcessListSortColumn > OS::ProcessModel::ColMemPss)
        CFG->ProcessListSortColumn += 1;
    if (savedProcessColumnSchemaVersion < 5 && CFG->ProcessListSortColumn > OS::ProcessModel::ColDisk)
        CFG->ProcessListSortColumn += 1;
    CFG->ProcessListSortColumn = qBound(0, CFG->ProcessListSortColumn, OS::ProcessModel::ColCount - 1);

    this->m_proxy->setSourceModel(this->m_model);
    this->m_treeProxy->setSourceModel(this->m_treeModel);
    this->m_treeProxy->setSortRole(Qt::UserRole);
    this->m_treeProxy->setSortCaseSensitivity(Qt::CaseInsensitive);
    this->m_treeProxy->setFilterRole(Qt::DisplayRole);
    this->m_treeProxy->setFilterCaseSensitivity(Qt::CaseInsensitive);
    this->m_treeProxy->setFilterKeyColumn(-1);
    this->m_treeProxy->setRecursiveFilteringEnabled(true);

    // Load persisted view toggles
    this->m_proxy->ShowKernelTasks     = CFG->ShowKernelTasks;
    this->m_proxy->ShowOtherUsersProcs = CFG->ShowOtherUsersProcs;
    this->m_model->SetShowKernelTasks(CFG->ShowKernelTasks);
    this->m_model->SetShowOtherUsersProcs(CFG->ShowOtherUsersProcs);

    QTableView *tv = this->ui->tableView;
    this->m_treeView = new QTreeView(this);
    tv->setIconSize(QSize(16, 16));
    this->m_treeView->setIconSize(QSize(16, 16));
    this->applyIconSetting();

    if (QVBoxLayout *vl = qobject_cast<QVBoxLayout *>(this->layout()))
    {
        const int tablePos = vl->indexOf(tv);
        if (tablePos >= 0)
            vl->insertWidget(tablePos + 1, this->m_treeView);
    }

    tv->setModel(this->m_proxy);

    QHeaderView *hv = tv->horizontalHeader();
    hv->setSectionsMovable(true);
    hv->setStretchLastSection(false);
    hv->setContextMenuPolicy(Qt::CustomContextMenu);
    hv->setSectionResizeMode(QHeaderView::Interactive);
    hv->setSectionResizeMode(OS::ProcessModel::ColCmdline, QHeaderView::Stretch);
    connect(hv, &QHeaderView::customContextMenuRequested, this, [this, hv](const QPoint &pos)
    {
        this->showHeaderContextMenu(hv, OS::ProcessModel::ColCount, [this](int col)
        {
            return this->m_model->headerData(col, Qt::Horizontal).toString();
        }, pos);
    });
    connect(hv, &QHeaderView::sectionMoved, this, [this]() { this->saveTableHeaderState(); });
    connect(hv, &QHeaderView::sectionResized, this, [this]() { this->saveTableHeaderState(); });

    tv->verticalHeader()->hide();
    tv->setEditTriggers(QAbstractItemView::NoEditTriggers);
    tv->setSelectionMode(QAbstractItemView::ExtendedSelection);
    tv->setContextMenuPolicy(Qt::CustomContextMenu);

    connect(tv, &QTableView::customContextMenuRequested, this, &ProcessesWidget::onTableContextMenu);

    // Reasonable default column widths
    tv->setColumnWidth(OS::ProcessModel::ColPid,      60);
    tv->setColumnWidth(OS::ProcessModel::ColName,    160);
    tv->setColumnWidth(OS::ProcessModel::ColUser,     90);
    tv->setColumnWidth(OS::ProcessModel::ColState,    90);
    tv->setColumnWidth(OS::ProcessModel::ColCpu,      75);
    tv->setColumnWidth(OS::ProcessModel::ColMemPss,   80);
    tv->setColumnWidth(OS::ProcessModel::ColMemRss,   80);
    tv->setColumnWidth(OS::ProcessModel::ColMemVirt,  80);
    tv->setColumnWidth(OS::ProcessModel::ColMemShared, 80);
    tv->setColumnWidth(OS::ProcessModel::ColMemText,  80);
    tv->setColumnWidth(OS::ProcessModel::ColMemData,  80);
    tv->setColumnWidth(OS::ProcessModel::ColDisk,     65);
    tv->setColumnWidth(OS::ProcessModel::ColNetwork,  105);
    tv->setColumnWidth(OS::ProcessModel::ColIoReads,  90);
    tv->setColumnWidth(OS::ProcessModel::ColIoWrites, 90);
    tv->setColumnWidth(OS::ProcessModel::ColIoReadsPerSec, 100);
    tv->setColumnWidth(OS::ProcessModel::ColIoWritesPerSec, 100);
    tv->setColumnWidth(OS::ProcessModel::ColThreads,  65);
    tv->setColumnWidth(OS::ProcessModel::ColPriority, 65);
    tv->setColumnWidth(OS::ProcessModel::ColNice,     50);
    // Hide less-common columns by default
    hv->hideSection(OS::ProcessModel::ColMemRss);
    hv->hideSection(OS::ProcessModel::ColMemVirt);
    hv->hideSection(OS::ProcessModel::ColMemShared);
    hv->hideSection(OS::ProcessModel::ColMemText);
    hv->hideSection(OS::ProcessModel::ColMemData);
    hv->hideSection(OS::ProcessModel::ColPriority);
    hv->hideSection(OS::ProcessModel::ColNice);
    hv->hideSection(OS::ProcessModel::ColIoReads);
    hv->hideSection(OS::ProcessModel::ColIoWrites);
    hv->hideSection(OS::ProcessModel::ColIoReadsPerSec);
    hv->hideSection(OS::ProcessModel::ColIoWritesPerSec);
    if (!resetProcessHeaderState && !CFG->ProcessListHeaderState.isEmpty())
    {
        hv->restoreState(CFG->ProcessListHeaderState);
    }
    if (migrateProcessNameFirstLayout)
    {
        // Through 1.0.8, PID was the first column. Migrate it once so names and icons
        // lead both process views, then preserve any column order chosen by the user.
        hv->moveSection(hv->visualIndex(OS::ProcessModel::ColName), 0);
    }
    const Qt::SortOrder initialSortOrder = (CFG->ProcessListSortOrder == static_cast<int>(Qt::AscendingOrder))
                                               ? Qt::AscendingOrder
                                               : Qt::DescendingOrder;
    hv->setSectionResizeMode(OS::ProcessModel::ColCmdline, QHeaderView::Stretch);
    tv->sortByColumn(CFG->ProcessListSortColumn, initialSortOrder);
    connect(hv, &QHeaderView::sortIndicatorChanged, this, [](int column, Qt::SortOrder order)
    {
        CFG->ProcessListSortColumn = column;
        CFG->ProcessListSortOrder  = static_cast<int>(order);
    });
    this->m_tableHeaderPersistenceEnabled = true;

    this->m_treeView->setModel(this->m_treeProxy);
    this->m_treeView->setSortingEnabled(true);
    this->m_treeView->setAlternatingRowColors(true);
    this->m_treeView->setSelectionMode(QAbstractItemView::ExtendedSelection);
    this->m_treeView->setSelectionBehavior(QAbstractItemView::SelectRows);
    this->m_treeView->setEditTriggers(QAbstractItemView::NoEditTriggers);
    this->m_treeView->setContextMenuPolicy(Qt::CustomContextMenu);
    this->m_treeView->setRootIsDecorated(true);
    // In the past we had PID for the original tree column, it looked odd since icons were added so now we show the hierarchy beside names and icons instead.
    this->m_treeView->setTreePosition(OS::ProcessTreeModel::ColName);
    this->m_treeView->setItemsExpandable(true);
    this->m_treeView->setAnimated(false);
    this->m_treeView->setUniformRowHeights(true);
    QHeaderView *treeHeader = this->m_treeView->header();
    treeHeader->setSectionsMovable(true);
    treeHeader->setContextMenuPolicy(Qt::CustomContextMenu);
    treeHeader->setSectionResizeMode(QHeaderView::Interactive);
    treeHeader->setStretchLastSection(false);
    treeHeader->setSectionResizeMode(OS::ProcessTreeModel::ColCmdline, QHeaderView::Stretch);
    connect(treeHeader, &QHeaderView::customContextMenuRequested, this, [this, treeHeader](const QPoint &pos)
    {
        this->showHeaderContextMenu(treeHeader, OS::ProcessTreeModel::ColCount, [this](int col)
        {
            return this->m_treeModel->headerData(col, Qt::Horizontal).toString();
        }, pos);
    });
    connect(treeHeader, &QHeaderView::sectionMoved, this, [this]() { this->saveTreeHeaderState(); });
    connect(treeHeader, &QHeaderView::sectionResized, this, [this]() { this->saveTreeHeaderState(); });
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColName, 220);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColUser, 90);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColState, 90);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColCpu, 75);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColMemPss, 80);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColMemRss, 80);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColMemVirt, 80);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColMemShared, 80);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColMemText, 80);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColMemData, 80);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColDisk, 65);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColNetwork, 105);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColIoReads, 90);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColIoWrites, 90);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColIoReadsPerSec, 100);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColIoWritesPerSec, 100);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColThreads, 65);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColPriority, 65);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColNice, 50);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColMemRss, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColMemVirt, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColMemShared, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColMemText, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColMemData, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColPriority, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColNice, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColIoReads, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColIoWrites, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColIoReadsPerSec, true);
    this->m_treeView->setColumnHidden(OS::ProcessTreeModel::ColIoWritesPerSec, true);
    connect(this->m_treeView, &QTreeView::expanded, this, [this]() { this->m_treeView->resizeColumnToContents(OS::ProcessTreeModel::ColName); });
    connect(this->m_treeView, &QTreeView::collapsed, this, [this]() { this->m_treeView->resizeColumnToContents(OS::ProcessTreeModel::ColName); });
    if (!resetProcessHeaderState && !CFG->ProcessTreeHeaderState.isEmpty())
    {
        treeHeader->restoreState(CFG->ProcessTreeHeaderState);
    }
    if (migrateProcessNameFirstLayout)
        treeHeader->moveSection(treeHeader->visualIndex(OS::ProcessTreeModel::ColName), 0);
    this->m_treeView->setColumnWidth(OS::ProcessTreeModel::ColPid, 65);
    treeHeader->setSectionResizeMode(OS::ProcessTreeModel::ColCmdline, QHeaderView::Stretch);
    this->syncAllProcessColumnVisibility();
    this->m_treeView->sortByColumn(CFG->ProcessListSortColumn, initialSortOrder);
    connect(treeHeader, &QHeaderView::sortIndicatorChanged, this, [](int column, Qt::SortOrder order)
    {
        CFG->ProcessListSortColumn = column;
        CFG->ProcessListSortOrder  = static_cast<int>(order);
    });
    this->m_treeHeaderPersistenceEnabled = true;
    if (savedProcessColumnSchemaVersion < PROCESS_COLUMN_SCHEMA_VERSION)
    {
        CFG->ProcessColumnSchemaVersion = PROCESS_COLUMN_SCHEMA_VERSION;
        this->saveTableHeaderState();
        this->saveTreeHeaderState();
    }
    this->updateIOMetricsEnabledState(false);
    this->updatePssMetricsEnabledState(false);
    connect(this->m_treeView, &QTreeView::customContextMenuRequested, this, &ProcessesWidget::onTreeContextMenu);

    // Del keyboard shortcut to terminate process
    QAction *terminate_action = new QAction(tr("Terminate  (SIGTERM)"), this);
    terminate_action->setShortcut(QKeySequence::Delete);
    terminate_action->setShortcutContext(Qt::WidgetShortcut);
    connect(terminate_action, &QAction::triggered, this, &ProcessesWidget::terminateSelectedProcesses);
    tv->addAction(terminate_action);
    this->m_treeView->addAction(terminate_action);

    this->m_networkElevateButton = new QToolButton(this);
    this->m_networkElevateButton->setToolButtonStyle(Qt::ToolButtonTextOnly);
    this->m_networkElevateButton->setCheckable(true);
    this->m_networkElevateButton->setText(tr("Root net"));
    this->ui->toolbarLayout->addWidget(this->m_networkElevateButton);

    connect(this->m_networkElevateButton, &QToolButton::clicked, this, [this](bool checked)
    {
        if (!this->m_processRefreshService)
            return;

        if (checked)
            this->m_processRefreshService->StartElevatedNetworkMonitor();
        else
            this->m_processRefreshService->StopElevatedNetworkMonitor();
    });

    if (this->m_processRefreshService)
    {
        connect(this->m_processRefreshService, &OS::ProcessRefreshService::networkElevationStateChanged,
                this, [this](OS::ProcessRefreshService::NetworkElevationState state)
        {
            this->syncNetworkElevationState(state);
            if (state == OS::ProcessRefreshService::NetworkElevationState::Active
                && this->m_active && !CFG->RefreshPaused && !this->m_tableContextMenuOpen)
            {
                this->startRefresh();
            }
        });
        connect(this->m_processRefreshService, &OS::ProcessRefreshService::networkElevationError,
                this, [this](const QString &message)
        {
            QMessageBox::warning(this, tr("Accurate Network Monitoring"), message);
        });
        this->syncNetworkElevationState(this->m_processRefreshService->GetNetworkElevationState());
    }
    else
    {
        this->syncNetworkElevationState(OS::ProcessRefreshService::NetworkElevationState::Unprivileged);
    }
    this->updateNetworkMetricsEnabledState(false);

    const int maxPerCorePct = 100 * this->m_model->LogicalCpuCount();
    QLabel *cpuModeLabel = new QLabel(tr("CPU:"), this);
    this->m_cpuModeCombo = new QComboBox(this);
    this->m_cpuModeCombo->addItem(tr("All cores (100%)"), false);
    this->m_cpuModeCombo->addItem(tr("Per core (%1%)").arg(maxPerCorePct), true);
    this->m_cpuModeCombo->setToolTip(tr("Switch CPU % scale between total across all cores (100%) and per-core total (%1%)").arg(maxPerCorePct));
    cpuModeLabel->setToolTip(this->m_cpuModeCombo->toolTip());

    this->ui->toolbarLayout->addWidget(cpuModeLabel);
    this->ui->toolbarLayout->addWidget(this->m_cpuModeCombo);

    connect(this->m_cpuModeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int)
    {
        this->setCpuPerCore(this->m_cpuModeCombo->currentData().toBool());
    });

    QLabel *viewModeLabel = new QLabel(tr("View:"), this);
    this->m_viewModeCombo = new QComboBox(this);
    this->m_viewModeCombo->addItem(tr("Group by application"), static_cast<int>(ViewMode::Grouped));
    this->m_viewModeCombo->addItem(tr("Table view (flat)"), static_cast<int>(ViewMode::Table));
    this->m_viewModeCombo->addItem(tr("Tree view (process tree)"), static_cast<int>(ViewMode::Tree));

    this->ui->toolbarLayout->addWidget(viewModeLabel);
    this->ui->toolbarLayout->addWidget(this->m_viewModeCombo);

    connect(this->m_viewModeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int)
    {
        const ViewMode mode = static_cast<ViewMode>(this->m_viewModeCombo->currentData().toInt());
        this->setViewMode(mode);
    });

    this->setCpuPerCore(CFG->ProcessCpuPerCore);

    ViewMode initialMode = ViewMode::Grouped;
    if (CFG->ProcessViewMode == static_cast<int>(ViewMode::Table))
        initialMode = ViewMode::Table;
    else if (CFG->ProcessViewMode == static_cast<int>(ViewMode::Tree))
        initialMode = ViewMode::Tree;
    else if (CFG->ProcessViewMode == static_cast<int>(ViewMode::Grouped))
        initialMode = ViewMode::Grouped;
    else if (CFG->ProcessTreeView)
        initialMode = ViewMode::Tree;

    this->setViewMode(initialMode);
}

void ProcessesWidget::SetViewMode(ViewMode mode)
{
    this->setViewMode(mode);
}

void ProcessesWidget::SetCpuPerCore(bool perCore)
{
    this->setCpuPerCore(perCore);
}

void ProcessesWidget::SetShowKernelTasks(bool checked)
{
    this->setShowKernelTasks(checked);
}

void ProcessesWidget::SetShowOtherUsersProcesses(bool checked)
{
    this->setShowOtherUsersProcesses(checked);
}

void ProcessesWidget::SetShowIcons(bool checked)
{
    this->setShowIcons(checked);
}

void ProcessesWidget::SetNetworkUseBits(bool useBits)
{
    this->setNetworkUseBits(useBits);
}

int ProcessesWidget::LogicalCpuCount() const
{
    return this->m_model ? this->m_model->LogicalCpuCount() : 1;
}

void ProcessesWidget::setViewMode(ViewMode mode)
{
    this->m_viewMode = mode;
    CFG->ProcessViewMode = static_cast<int>(mode);
    CFG->ProcessTreeView = (mode != ViewMode::Table);

    if (this->m_viewModeCombo)
    {
        this->m_viewModeCombo->blockSignals(true);
        const int idx = this->m_viewModeCombo->findData(static_cast<int>(mode));
        if (idx >= 0)
            this->m_viewModeCombo->setCurrentIndex(idx);
        this->m_viewModeCombo->blockSignals(false);
    }

    this->syncSortIndicators();

    const bool isTable = (mode == ViewMode::Table);
    const QList<OS::Process> &snapshot = this->m_lastProcessSnapshot.isEmpty()
                                         ? this->m_model->GetProcesses()
                                         : this->m_lastProcessSnapshot;

    if (mode == ViewMode::Grouped)
    {
        this->m_treeModel->SetMode(OS::ProcessTreeModel::Mode::ApplicationGrouped);
        this->m_treeModel->SetProcesses(this->filteredProcessesForTree(snapshot));
        if (this->m_treeModel->rowCount() > 0)
            this->m_treeView->resizeColumnToContents(OS::ProcessTreeModel::ColName);
    }
    else if (mode == ViewMode::Tree)
    {
        this->m_treeModel->SetMode(OS::ProcessTreeModel::Mode::ProcessHierarchy);
        this->m_treeModel->SetProcesses(this->filteredProcessesForTree(snapshot));
        if (this->m_treeModel->rowCount() > 0)
            this->m_treeView->resizeColumnToContents(OS::ProcessTreeModel::ColName);
    }
    else // Table
    {
        this->m_model->SetProcesses(snapshot);
    }

    if (this->m_treeView && this->ui->tableView)
    {
        this->ui->tableView->setVisible(isTable);
        this->m_treeView->setVisible(!isTable);
    }

    this->updateStatusBar();
}

void ProcessesWidget::setTreeViewMode(bool enabled)
{
    this->setViewMode(enabled ? ViewMode::Tree : ViewMode::Table);
}

void ProcessesWidget::setCpuPerCore(bool perCore)
{
    CFG->ProcessCpuPerCore = perCore;

    if (this->m_cpuModeCombo)
    {
        this->m_cpuModeCombo->blockSignals(true);
        const int idx = this->m_cpuModeCombo->findData(perCore);
        if (idx >= 0)
            this->m_cpuModeCombo->setCurrentIndex(idx);
        this->m_cpuModeCombo->blockSignals(false);
    }

    this->m_model->SetCpuPerCore(perCore);
    this->m_treeModel->SetCpuPerCore(perCore);

    if (perCore)
        this->ensureCpuColumnWidth();
}

void ProcessesWidget::ensureCpuColumnWidth()
{
    if (!CFG->ProcessCpuPerCore)
        return;

    const QString maxLabel = QString::number(100.0 * static_cast<double>(this->m_model->LogicalCpuCount()), 'f', 1) + QStringLiteral(" %");
    auto widenView = [&maxLabel](QAbstractItemView *view, const QHeaderView *header, int col)
    {
        if (!view || !header || header->isSectionHidden(col))
            return;

        const QFontMetrics fm = view->fontMetrics();
        const int minWidth = qMax(fm.horizontalAdvance(QStringLiteral("9999.9 %")),
                                  fm.horizontalAdvance(maxLabel)) + 18;
        if (auto *tv = qobject_cast<QTableView *>(view))
        {
            if (tv->columnWidth(col) < minWidth)
                tv->setColumnWidth(col, minWidth);
        }
        else if (auto *trv = qobject_cast<QTreeView *>(view))
        {
            if (trv->columnWidth(col) < minWidth)
                trv->setColumnWidth(col, minWidth);
        }
    };

    if (this->ui->tableView)
        widenView(this->ui->tableView, this->ui->tableView->horizontalHeader(), OS::ProcessModel::ColCpu);
    if (this->m_treeView)
        widenView(this->m_treeView, this->m_treeView->header(), OS::ProcessTreeModel::ColCpu);
}

void ProcessesWidget::syncSortIndicators()
{
    const int sortCol = qBound(0, CFG->ProcessListSortColumn, OS::ProcessModel::ColCount - 1);
    const Qt::SortOrder sortOrder = (CFG->ProcessListSortOrder == static_cast<int>(Qt::AscendingOrder))
                                        ? Qt::AscendingOrder
                                        : Qt::DescendingOrder;

    if (this->ui->tableView)
    {
        const QHeaderView *hv = this->ui->tableView->horizontalHeader();
        if (!hv || hv->sortIndicatorSection() != sortCol || hv->sortIndicatorOrder() != sortOrder)
            this->ui->tableView->sortByColumn(sortCol, sortOrder);
    }

    if (this->m_treeView)
    {
        const QHeaderView *th = this->m_treeView->header();
        if (!th || th->sortIndicatorSection() != sortCol || th->sortIndicatorOrder() != sortOrder)
            this->m_treeView->sortByColumn(sortCol, sortOrder);
    }
}

void ProcessesWidget::SetActive(bool active)
{
    if (this->m_active == active)
        return;

    this->m_active = active;
    if (this->m_processRefreshService)
        this->m_processRefreshService->SetNetworkHelperPaused(!active);

    if (active)
    {
        if (CFG->PerfNetworkUseBits != this->m_lastNetworkUseBits)
        {
            this->m_lastNetworkUseBits = CFG->PerfNetworkUseBits;
            this->m_model->RefreshNetworkFormatting();
            this->m_treeModel->RefreshNetworkFormatting();
        }
        // Refresh immediately when user switches to Processes tab.
        this->startRefresh();
        this->m_refreshTimer->start(CFG->RefreshRateMs);
    }
    else
    {
        this->m_refreshTimer->stop();
        this->m_refreshPending = false;
        this->m_pendingSelectPid = 0;
    }
}

// ── Slots ─────────────────────────────────────────────────────────────────────

void ProcessesWidget::onTimerTick()
{
    if (CFG->RefreshPaused)
        return;
    this->startRefresh();
}

void ProcessesWidget::startRefresh()
{
    if (CFG->RefreshPaused)
    {
        this->m_refreshPending = false;
        return;
    }

    if (this->m_tableContextMenuOpen)
    {
        this->m_refreshPending = true;
        return;
    }

    if (this->m_refreshInFlight)
    {
        this->m_refreshPending = true;
        return;
    }

    this->m_refreshInFlight = true;
    this->m_refreshPending = false;
    ++this->m_refreshToken;

    OS::Process::LoadOptions options;
    options.IncludeKernelTasks = this->m_proxy->ShowKernelTasks;
    options.IncludeOtherUsers = this->m_proxy->ShowOtherUsersProcs;
    options.MyUID = ::getuid();
    options.CollectIOMetrics = CFG->IOMetricsEnabled;
    options.CollectPssMetrics = CFG->PssMetricsEnabled;
    options.CollectNetworkMetrics = CFG->NetworkMetricsEnabled;
    options.IsSuperuser = CFG->IsSuperuser;
    options.EffectiveUID = CFG->EUID;

    if (!this->m_processRefreshService)
    {
        this->m_refreshInFlight = false;
        return;
    }

    this->m_processRefreshService->RequestSnapshot(OS::ProcessRefreshService::Consumer::Processes,
                                                   this->m_refreshToken,
                                                   options);
}

void ProcessesWidget::onRefreshFinished(int consumer, quint64 token, const QList<OS::Process> &processes, int totalTasks, qlonglong totalThreads)
{
    if (consumer != static_cast<int>(OS::ProcessRefreshService::Consumer::Processes) || token != this->m_refreshToken)
        return;

    this->m_refreshInFlight = false;

    if (!this->m_active)
        return;

    if (this->m_tableContextMenuOpen)
    {
        this->m_refreshPending = true;
        return;
    }

    UIHelper::TableSelectionSnapshot tableSnapshot;
    TreeStateSnapshot treeState;

    if (this->m_viewMode == ViewMode::Table)
    {
        tableSnapshot = UIHelper::CaptureTableSelection(this->ui->tableView, OS::ProcessModel::ColPid, std::bind(&ProcessesWidget::tableSelectionKeyFromProxy, this, std::placeholders::_1));
    }
    else
    {
        treeState = this->captureTreeState();
    }

    this->m_lastProcessSnapshot = processes;
    this->m_totalTasks = totalTasks;
    this->m_totalThreads = totalThreads;
    if (this->m_appRegistry)
        this->m_appRegistry->Annotate(this->m_lastProcessSnapshot);

    const pid_t pendingSelectPid = this->m_pendingSelectPid;
    this->m_pendingSelectPid = 0;

    if (this->m_viewMode != ViewMode::Table)
    {
        this->m_treeModel->SetProcesses(this->filteredProcessesForTree(this->m_lastProcessSnapshot));
        this->restoreTreeStateDeferred(treeState, pendingSelectPid);
    }
    else
    {
        this->m_model->SetProcesses(this->m_lastProcessSnapshot);
        UIHelper::RestoreTableSelection(
            this->ui->tableView,
            OS::ProcessModel::ColPid,
            this->m_model->rowCount(),
            [this](int row) -> QModelIndex { return this->m_model->index(row, OS::ProcessModel::ColPid); },
            [this](const QModelIndex &sourceIndex) -> QModelIndex { return this->m_proxy->mapFromSource(sourceIndex); },
            [this](const QModelIndex &sourceKeyIndex) -> QVariant { return this->m_model->data(sourceKeyIndex, Qt::UserRole); },
            tableSnapshot);
        if (pendingSelectPid > 0)
            this->selectProcessInTable(pendingSelectPid);
    }

    this->updateStatusBar();

    if (this->m_active && this->m_refreshPending && !CFG->RefreshPaused)
    {
        this->m_refreshPending = false;
        QMetaObject::invokeMethod(this, &ProcessesWidget::startRefresh, Qt::QueuedConnection);
    }
}

void ProcessesWidget::onHeaderContextMenu(const QPoint &pos)
{
    QHeaderView *hv = this->ui->tableView->horizontalHeader();
    this->showHeaderContextMenu(hv, OS::ProcessModel::ColCount, [this](int col)
    {
        return this->m_model->headerData(col, Qt::Horizontal).toString();
    }, pos);
}

void ProcessesWidget::showHeaderContextMenu(QHeaderView *header, int columnCount, const std::function<QString(int)> &titleForColumn, const QPoint &pos)
{
    if (!header)
        return;

    QMenu menu(this);

    for (int col = 0; col < columnCount; ++col)
    {
        QAction *action = menu.addAction(titleForColumn(col));
        action->setCheckable(true);
        action->setChecked(!header->isSectionHidden(col));
        connect(action, &QAction::triggered, this, [this, col](bool checked)
        {
            this->syncProcessColumnVisibility(col, !checked);
            if (checked && col == OS::ProcessModel::ColCpu)
                this->ensureCpuColumnWidth();
            this->saveTableHeaderState();
            this->saveTreeHeaderState();
            this->updateIOMetricsEnabledState();
            this->updatePssMetricsEnabledState();
            this->updateNetworkMetricsEnabledState();
        });
    }

    menu.addSeparator();
    this->addCpuUsageMenu(&menu);

    QAction *netBitsAction = menu.addAction(tr("Show network speeds in bits"));
    netBitsAction->setCheckable(true);
    netBitsAction->setChecked(CFG->PerfNetworkUseBits);
    connect(netBitsAction, &QAction::triggered, this, [this](bool checked)
    {
        this->setNetworkUseBits(checked);
    });

    QAction *elevateNetAction = menu.addAction(tr("Accurate network stats (root)"));
    elevateNetAction->setCheckable(true);
    if (CFG->IsSuperuser)
    {
        elevateNetAction->setChecked(true);
        elevateNetAction->setEnabled(false);
    }
    else if (this->m_processRefreshService)
    {
        const auto state = this->m_processRefreshService->GetNetworkElevationState();
        elevateNetAction->setChecked(state != OS::ProcessRefreshService::NetworkElevationState::Unprivileged);
        elevateNetAction->setEnabled(state != OS::ProcessRefreshService::NetworkElevationState::Starting);
        connect(elevateNetAction, &QAction::triggered, this, [this](bool checked)
        {
            if (!this->m_processRefreshService)
                return;
            if (checked)
                this->m_processRefreshService->StartElevatedNetworkMonitor();
            else
                this->m_processRefreshService->StopElevatedNetworkMonitor();
        });
    }
    else
    {
        elevateNetAction->setChecked(false);
        elevateNetAction->setEnabled(false);
    }

    UIHelper::AddGlobalContextMenuItems(&menu, this);

    menu.exec(header->mapToGlobal(pos));
}

void ProcessesWidget::saveTableHeaderState() const
{
    if (!this->m_tableHeaderPersistenceEnabled)
        return;

    if (QHeaderView *header = this->ui->tableView ? this->ui->tableView->horizontalHeader() : nullptr)
        CFG->ProcessListHeaderState = header->saveState();
}

void ProcessesWidget::saveTreeHeaderState() const
{
    if (!this->m_treeHeaderPersistenceEnabled)
        return;

    if (this->m_treeView && this->m_treeView->header())
        CFG->ProcessTreeHeaderState = this->m_treeView->header()->saveState();
}

void ProcessesWidget::syncProcessColumnVisibility(int column, bool hidden)
{
    if (column < 0 || column >= OS::ProcessModel::ColCount)
        return;

    if (QHeaderView *tableHeader = this->ui && this->ui->tableView ? this->ui->tableView->horizontalHeader() : nullptr)
        tableHeader->setSectionHidden(column, hidden);
    if (this->m_treeView)
        this->m_treeView->setColumnHidden(column, hidden);
}

void ProcessesWidget::syncAllProcessColumnVisibility()
{
    if (!this->ui || !this->ui->tableView || !this->m_treeView)
        return;

    QHeaderView *tableHeader = this->ui->tableView->horizontalHeader();
    QHeaderView *treeHeader = this->m_treeView->header();
    if (!tableHeader || !treeHeader)
        return;

    for (int col = 0; col < OS::ProcessModel::ColCount; ++col)
    {
        const bool visible = !tableHeader->isSectionHidden(col) || !treeHeader->isSectionHidden(col);
        this->syncProcessColumnVisibility(col, !visible);
    }
}

bool ProcessesWidget::anyIOMetricsColumnVisible() const
{
    const QHeaderView *tableHeader = this->ui && this->ui->tableView ? this->ui->tableView->horizontalHeader() : nullptr;
    const QHeaderView *treeHeader = this->m_treeView ? this->m_treeView->header() : nullptr;
    if (!tableHeader && !treeHeader)
        return false;

    auto isVisible = [&](int col) {
        if (tableHeader && !tableHeader->isSectionHidden(col))
            return true;
        if (treeHeader && !treeHeader->isSectionHidden(col))
            return true;
        return false;
    };

    return isVisible(OS::ProcessModel::ColDisk)
           || isVisible(OS::ProcessModel::ColIoReads)
           || isVisible(OS::ProcessModel::ColIoWrites)
           || isVisible(OS::ProcessModel::ColIoReadsPerSec)
           || isVisible(OS::ProcessModel::ColIoWritesPerSec);
}

void ProcessesWidget::updateIOMetricsEnabledState(bool triggerImmediateRefresh)
{
    const bool enabled = this->anyIOMetricsColumnVisible();
    const bool changed = (CFG->IOMetricsEnabled != enabled);

    CFG->IOMetricsEnabled = enabled;

    if (changed && enabled && triggerImmediateRefresh && this->m_active && !CFG->RefreshPaused && !this->m_tableContextMenuOpen)
        this->startRefresh();
}

bool ProcessesWidget::anyPssMetricsColumnVisible() const
{
    const QHeaderView *tableHeader = this->ui && this->ui->tableView ? this->ui->tableView->horizontalHeader() : nullptr;
    const QHeaderView *treeHeader = this->m_treeView ? this->m_treeView->header() : nullptr;
    if (!tableHeader && !treeHeader)
        return false;

    if (tableHeader && !tableHeader->isSectionHidden(OS::ProcessModel::ColMemPss))
        return true;
    if (treeHeader && !treeHeader->isSectionHidden(OS::ProcessTreeModel::ColMemPss))
        return true;
    return false;
}

void ProcessesWidget::updatePssMetricsEnabledState(bool triggerImmediateRefresh)
{
    const bool enabled = this->anyPssMetricsColumnVisible();
    const bool changed = (CFG->PssMetricsEnabled != enabled);

    CFG->PssMetricsEnabled = enabled;

    if (changed && enabled && triggerImmediateRefresh && this->m_active && !CFG->RefreshPaused && !this->m_tableContextMenuOpen)
        this->startRefresh();
}

bool ProcessesWidget::anyNetworkMetricsColumnVisible() const
{
    const QHeaderView *tableHeader = this->ui && this->ui->tableView ? this->ui->tableView->horizontalHeader() : nullptr;
    const QHeaderView *treeHeader = this->m_treeView ? this->m_treeView->header() : nullptr;
    if (!tableHeader && !treeHeader)
        return false;

    if (tableHeader && !tableHeader->isSectionHidden(OS::ProcessModel::ColNetwork))
        return true;
    if (treeHeader && !treeHeader->isSectionHidden(OS::ProcessTreeModel::ColNetwork))
        return true;
    return false;
}

void ProcessesWidget::updateNetworkMetricsEnabledState(bool triggerImmediateRefresh)
{
    const bool enabled = this->anyNetworkMetricsColumnVisible();
    const bool changed = (CFG->NetworkMetricsEnabled != enabled);

    CFG->NetworkMetricsEnabled = enabled;

    if (this->m_networkElevateButton)
        this->m_networkElevateButton->setVisible(enabled && !CFG->IsSuperuser);

    if (!enabled && this->m_processRefreshService
        && this->m_processRefreshService->GetNetworkElevationState() != OS::ProcessRefreshService::NetworkElevationState::Unprivileged)
    {
        this->m_processRefreshService->StopElevatedNetworkMonitor();
    }

    if (changed && enabled && triggerImmediateRefresh && this->m_active && !CFG->RefreshPaused && !this->m_tableContextMenuOpen)
        this->startRefresh();
}

void ProcessesWidget::syncNetworkElevationState(OS::ProcessRefreshService::NetworkElevationState state)
{
    const bool accurate = CFG->IsSuperuser
                          || (state == OS::ProcessRefreshService::NetworkElevationState::Active);
    this->m_model->SetNetworkAccurate(accurate);
    this->m_treeModel->SetNetworkAccurate(accurate);

    if (!this->m_networkElevateButton)
        return;

    const QSignalBlocker blocker(this->m_networkElevateButton);
    switch (state)
    {
        case OS::ProcessRefreshService::NetworkElevationState::Unprivileged:
            this->m_networkElevateButton->setEnabled(true);
            this->m_networkElevateButton->setChecked(false);
            this->m_networkElevateButton->setText(tr("Root net"));
            this->m_networkElevateButton->setToolTip(tr("Elevate with root privileges to capture UDP/QUIC and all users' network traffic"));
            break;
        case OS::ProcessRefreshService::NetworkElevationState::Starting:
            this->m_networkElevateButton->setEnabled(false);
            this->m_networkElevateButton->setChecked(true);
            this->m_networkElevateButton->setText(tr("Elevating..."));
            this->m_networkElevateButton->setToolTip(tr("Starting elevated root network monitor..."));
            break;
        case OS::ProcessRefreshService::NetworkElevationState::Active:
            this->m_networkElevateButton->setEnabled(true);
            this->m_networkElevateButton->setChecked(true);
            this->m_networkElevateButton->setText(tr("Root net"));
            this->m_networkElevateButton->setToolTip(tr("Root network monitor active (TCP + UDP, all users). Click to stop."));
            break;
    }
}

void ProcessesWidget::setNetworkUseBits(bool useBits)
{
    CFG->PerfNetworkUseBits = useBits;
    CFG->Save();
    this->m_lastNetworkUseBits = CFG->PerfNetworkUseBits;
    this->m_model->RefreshNetworkFormatting();
    this->m_treeModel->RefreshNetworkFormatting();
}

void ProcessesWidget::onTableContextMenu(const QPoint &pos)
{
    // Pause refresh during context menu so we don't loose the selection
    this->m_tableContextMenuOpen = true;

    const QModelIndex clickedIndex = this->ui->tableView->indexAt(pos);
    const QModelIndex targetIndex = clickedIndex.isValid() ? clickedIndex : this->ui->tableView->currentIndex();
    this->m_contextMenuTargetIndex = targetIndex;
    const bool hasTargetCell = targetIndex.isValid();
    const QModelIndexList selectedRowsIdx = this->ui->tableView->selectionModel()->selectedRows();
    QList<int> selectedRows;
    selectedRows.reserve(selectedRowsIdx.size());
    for (const QModelIndex &idx : selectedRowsIdx)
        selectedRows.append(idx.row());
    std::sort(selectedRows.begin(), selectedRows.end());
    const bool hasSelectedRows = !selectedRows.isEmpty();
    const bool multipleRowsSelected = selectedRows.size() > 1;
    const bool hasRowTarget = hasTargetCell || hasSelectedRows;

    const QList<pid_t> pids = this->selectedPids();
    const bool hasSelection = !pids.isEmpty();

    QMenu menu(this);

    // ── Copy submenu ────────────────────────────────────────────────────────
    QMenu *copyMenu = menu.addMenu(tr("Copy"));

    QAction *copyRowAct = copyMenu->addAction(tr("Entire row"));
    copyRowAct->setEnabled(hasRowTarget);
    connect(copyRowAct, &QAction::triggered, this, &ProcessesWidget::copyRowSelectionToClipboard);

    QAction *copyCellAct = copyMenu->addAction(tr("Selected cell"));
    copyCellAct->setEnabled(hasTargetCell && !multipleRowsSelected);
    connect(copyCellAct, &QAction::triggered, this, &ProcessesWidget::copyCellSelectionToClipboard);

    QString copyPIDLabel;
    if (multipleRowsSelected)
        copyPIDLabel = tr("PIDs");
    else
        copyPIDLabel = tr("PID");

    QAction *copyPidAct = copyMenu->addAction(copyPIDLabel);
    copyPidAct->setEnabled(hasSelection);
    connect(copyPidAct, &QAction::triggered, this, &ProcessesWidget::copySelectedPidsToClipboard);

    menu.addSeparator();

    // ── View submenu — always visible ────────────────────────────────────────
    QMenu *viewMenu = menu.addMenu(tr("View"));
    this->populateViewMenu(viewMenu);
    // ── Send signal submenu — requires selection ────────────────────────────
    menu.addSeparator();
    QMenu *signalMenu = menu.addMenu(tr("Send signal"));
    signalMenu->setEnabled(hasSelection);

    struct { const char *label; int sig; } commonSignals[] =
    {
        { "SIGTERM  (15) — Terminate",   SIGTERM  },
        { "SIGKILL   (9) — Kill (force)", SIGKILL  },
        { "SIGHUP    (1) — Hangup",       SIGHUP   },
        { "SIGSTOP  (19) — Stop",         SIGSTOP  },
        { "SIGCONT  (18) — Continue",     SIGCONT  },
        { "SIGINT    (2) — Interrupt",    SIGINT   },
        { "SIGUSR1  (10) — User 1",       SIGUSR1  },
        { "SIGUSR2  (12) — User 2",       SIGUSR2  },
    };
    for (const auto &s : commonSignals)
    {
        QAction *a = signalMenu->addAction(tr(s.label));
        a->setData(s.sig);
        connect(a, &QAction::triggered, this, [this, s]()
        {
            this->sendSignalToSelected(s.sig);
        });
    }

    signalMenu->addSeparator();
    QAction *customSig = signalMenu->addAction(tr("Custom signal..."));
    connect(customSig, &QAction::triggered, this, &ProcessesWidget::promptAndSendCustomSignal);

    // ── Quick-access kill / term — requires selection ───────────────────────
    menu.addSeparator();
    QAction *termAction = menu.addAction(tr("Terminate  (SIGTERM)"));
    termAction->setEnabled(hasSelection);
    termAction->setShortcut(QKeySequence::Delete);
    termAction->setShortcutVisibleInContextMenu(true);
    connect(termAction, &QAction::triggered, this, &ProcessesWidget::terminateSelectedProcesses);

    QAction *killAction = menu.addAction(tr("Kill  (SIGKILL)"));
    killAction->setEnabled(hasSelection);
    killAction->setIcon(style()->standardIcon(QStyle::SP_MessageBoxCritical));
    connect(killAction, &QAction::triggered, this, &ProcessesWidget::killSelectedProcesses);

    // ── Priority ─────────────────────────────────────────────────────────────
    menu.addSeparator();
    QAction *reniceAction = menu.addAction(tr("Change priority (renice)..."));
    reniceAction->setEnabled(hasSelection);
    connect(reniceAction, &QAction::triggered, this, &ProcessesWidget::reniceSelected);

    menu.addSeparator();
    UIHelper::AddRefreshIntervalContextMenu(&menu, this->m_refreshTimer, this->m_active);
    UIHelper::AddGlobalContextMenuItems(&menu, this);

    menu.exec(this->ui->tableView->viewport()->mapToGlobal(pos));

    this->m_contextMenuTargetIndex = QModelIndex();
    this->m_tableContextMenuOpen = false;
    if (this->m_active && this->m_refreshPending && !CFG->RefreshPaused)
        this->startRefresh();
}

void ProcessesWidget::onTreeContextMenu(const QPoint &pos)
{
    this->m_tableContextMenuOpen = true;

    const QModelIndex clickedIndex = this->m_treeView->indexAt(pos);
    const QModelIndex targetIndex = clickedIndex.isValid() ? clickedIndex : this->m_treeView->currentIndex();
    this->m_contextMenuTargetIndex = targetIndex;
    const bool hasTargetCell = targetIndex.isValid();
    const QModelIndexList selectedRowsIdx = this->m_treeView->selectionModel() ? this->m_treeView->selectionModel()->selectedRows() : QModelIndexList();
    const bool multipleRowsSelected = selectedRowsIdx.size() > 1;
    const bool hasRowTarget = hasTargetCell || !selectedRowsIdx.isEmpty();

    const QList<pid_t> pids = this->selectedPids();
    const bool hasSelection = !pids.isEmpty();

    QMenu menu(this);

    // ── Copy submenu ────────────────────────────────────────────────────────
    QMenu *copyMenu = menu.addMenu(tr("Copy"));

    QAction *copyRowAct = copyMenu->addAction(tr("Entire row"));
    copyRowAct->setEnabled(hasRowTarget);
    connect(copyRowAct, &QAction::triggered, this, &ProcessesWidget::copyRowSelectionToClipboard);

    QAction *copyCellAct = copyMenu->addAction(tr("Selected cell"));
    copyCellAct->setEnabled(hasTargetCell && !multipleRowsSelected);
    connect(copyCellAct, &QAction::triggered, this, &ProcessesWidget::copyCellSelectionToClipboard);

    QString copyPIDLabel = (pids.size() > 1) ? tr("PIDs") : tr("PID");
    QAction *copyPidAct = copyMenu->addAction(copyPIDLabel);
    copyPidAct->setEnabled(hasSelection);
    connect(copyPidAct, &QAction::triggered, this, &ProcessesWidget::copySelectedPidsToClipboard);

    menu.addSeparator();

    // ── View submenu — always visible ────────────────────────────────────────
    QMenu *viewMenu = menu.addMenu(tr("View"));
    this->populateViewMenu(viewMenu);

    // ── Send signal submenu — requires selection ────────────────────────────
    menu.addSeparator();
    QMenu *signalMenu = menu.addMenu(tr("Send signal"));
    signalMenu->setEnabled(hasSelection);

    struct { const char *label; int sig; } commonSignals[] =
    {
        { "SIGTERM  (15) — Terminate",   SIGTERM  },
        { "SIGKILL   (9) — Kill (force)", SIGKILL  },
        { "SIGHUP    (1) — Hangup",       SIGHUP   },
        { "SIGSTOP  (19) — Stop",         SIGSTOP  },
        { "SIGCONT  (18) — Continue",     SIGCONT  },
        { "SIGINT    (2) — Interrupt",    SIGINT   },
        { "SIGUSR1  (10) — User 1",       SIGUSR1  },
        { "SIGUSR2  (12) — User 2",       SIGUSR2  },
    };
    for (const auto &s : commonSignals)
    {
        QAction *a = signalMenu->addAction(tr(s.label));
        a->setData(s.sig);
        connect(a, &QAction::triggered, this, [this, s]()
        {
            this->sendSignalToSelected(s.sig);
        });
    }

    signalMenu->addSeparator();
    QAction *customSig = signalMenu->addAction(tr("Custom signal..."));
    connect(customSig, &QAction::triggered, this, &ProcessesWidget::promptAndSendCustomSignal);

    menu.addSeparator();
    QAction *termAction = menu.addAction(tr("Terminate  (SIGTERM)"));
    termAction->setEnabled(hasSelection);
    termAction->setShortcut(QKeySequence::Delete);
    termAction->setShortcutVisibleInContextMenu(true);
    connect(termAction, &QAction::triggered, this, &ProcessesWidget::terminateSelectedProcesses);

    QAction *killAction = menu.addAction(tr("Kill  (SIGKILL)"));
    killAction->setEnabled(hasSelection);
    killAction->setIcon(style()->standardIcon(QStyle::SP_MessageBoxCritical));
    connect(killAction, &QAction::triggered, this, &ProcessesWidget::killSelectedProcesses);

    QAction *reniceAction = menu.addAction(tr("Change priority (renice)..."));
    reniceAction->setEnabled(hasSelection);
    connect(reniceAction, &QAction::triggered, this, &ProcessesWidget::reniceSelected);

    menu.addSeparator();
    UIHelper::AddRefreshIntervalContextMenu(&menu, this->m_refreshTimer, this->m_active);
    UIHelper::AddGlobalContextMenuItems(&menu, this);

    menu.exec(this->m_treeView->viewport()->mapToGlobal(pos));

    this->m_contextMenuTargetIndex = QModelIndex();
    this->m_tableContextMenuOpen = false;
    if (this->m_active && this->m_refreshPending && !CFG->RefreshPaused)
        this->startRefresh();
}

// ── Helpers ───────────────────────────────────────────────────────────────────

void ProcessesWidget::addCpuUsageMenu(QMenu *menu)
{
    if (!menu)
        return;

    QMenu *cpuMenu = menu->addMenu(tr("CPU usage"));
    QActionGroup *cpuGroup = new QActionGroup(cpuMenu);
    cpuGroup->setExclusive(true);

    const int maxPerCorePct = 100 * this->m_model->LogicalCpuCount();

    QAction *allCoresAct = cpuMenu->addAction(tr("Total across all cores (100%)"));
    allCoresAct->setCheckable(true);
    allCoresAct->setActionGroup(cpuGroup);
    allCoresAct->setChecked(!CFG->ProcessCpuPerCore);
    connect(allCoresAct, &QAction::triggered, this, [this]() { this->setCpuPerCore(false); });

    QAction *perCoreAct = cpuMenu->addAction(tr("Per core (%1%)").arg(maxPerCorePct));
    perCoreAct->setCheckable(true);
    perCoreAct->setActionGroup(cpuGroup);
    perCoreAct->setChecked(CFG->ProcessCpuPerCore);
    connect(perCoreAct, &QAction::triggered, this, [this]() { this->setCpuPerCore(true); });
}

void ProcessesWidget::populateViewMenu(QMenu *viewMenu)
{
    if (!viewMenu)
        return;

    QAction *kernelAct = viewMenu->addAction(tr("Kernel tasks"));
    kernelAct->setCheckable(true);
    kernelAct->setChecked(this->m_proxy->ShowKernelTasks);
    connect(kernelAct, &QAction::toggled, this, &ProcessesWidget::setShowKernelTasks);

    QAction *otherUsersAct = viewMenu->addAction(tr("Processes of other users"));
    otherUsersAct->setCheckable(true);
    otherUsersAct->setChecked(this->m_proxy->ShowOtherUsersProcs);
    connect(otherUsersAct, &QAction::toggled, this, &ProcessesWidget::setShowOtherUsersProcesses);

    QAction *iconsAct = viewMenu->addAction(tr("Show icons"));
    iconsAct->setCheckable(true);
    iconsAct->setChecked(CFG->ShowProcessIcons);
    connect(iconsAct, &QAction::toggled, this, &ProcessesWidget::setShowIcons);

    viewMenu->addSeparator();
    QActionGroup *modeGroup = new QActionGroup(viewMenu);

    QAction *groupedAct = viewMenu->addAction(tr("Group by application"));
    groupedAct->setCheckable(true);
    groupedAct->setActionGroup(modeGroup);
    groupedAct->setChecked(this->m_viewMode == ViewMode::Grouped);
    connect(groupedAct, &QAction::triggered, this, [this]() { this->setViewMode(ViewMode::Grouped); });

    QAction *tableModeAct = viewMenu->addAction(tr("Table view (flat)"));
    tableModeAct->setCheckable(true);
    tableModeAct->setActionGroup(modeGroup);
    tableModeAct->setChecked(this->m_viewMode == ViewMode::Table);
    connect(tableModeAct, &QAction::triggered, this, [this]() { this->setViewMode(ViewMode::Table); });

    QAction *treeModeAct = viewMenu->addAction(tr("Tree view (process tree)"));
    treeModeAct->setCheckable(true);
    treeModeAct->setActionGroup(modeGroup);
    treeModeAct->setChecked(this->m_viewMode == ViewMode::Tree);
    connect(treeModeAct, &QAction::triggered, this, [this]() { this->setViewMode(ViewMode::Tree); });

    viewMenu->addSeparator();
    this->addCpuUsageMenu(viewMenu);
}

void ProcessesWidget::updateStatusBar()
{
    int visibleTasks = 0;
    qlonglong visibleThreads = 0;
    const bool isTable = (this->m_viewMode == ViewMode::Table);
    const QSortFilterProxyModel *proxy = isTable
                                         ? static_cast<const QSortFilterProxyModel *>(this->m_proxy)
                                         : this->m_treeProxy;
    const int threadColumn = isTable
                             ? static_cast<int>(OS::ProcessModel::ColThreads)
                             : static_cast<int>(OS::ProcessTreeModel::ColThreads);

    // Walk accepted rows, including children in collapsed branches. In Grouped view,
    // skip synthetic group headers (which aggregate child threads) and count only real processes.
    const auto countRows = [&](const auto &self, const QModelIndex &parent) -> void
    {
        const int rows = proxy->rowCount(parent);
        for (int row = 0; row < rows; ++row)
        {
            const QModelIndex proxyIdx = proxy->index(row, 0, parent);
            bool isGroupHeader = false;
            if (!isTable)
            {
                const QModelIndex srcIdx = this->m_treeProxy->mapToSource(proxyIdx);
                isGroupHeader = this->m_treeModel->IsGroupIndex(srcIdx);
            }

            if (!isGroupHeader)
            {
                ++visibleTasks;
                visibleThreads += qMax(0, proxy->index(row, threadColumn, parent).data(Qt::UserRole).toInt());
            }

            if (!isTable)
                self(self, proxyIdx);
        }
    };
    countRows(countRows, QModelIndex());

    QString text = tr("Tasks: %1  Threads: %2").arg(visibleTasks).arg(visibleThreads);
    if (this->m_totalTasks > 0 && visibleTasks < this->m_totalTasks)
        text += tr(" (Total including filtered items: Tasks: %1  Threads: %2)").arg(this->m_totalTasks).arg(this->m_totalThreads);

    this->ui->statusLabel->setText(text);
}

void ProcessesWidget::copyRowSelectionToClipboard()
{
    if (this->m_viewMode == ViewMode::Table)
    {
        if (!this->ui->tableView || !this->ui->tableView->model())
            return;

        QModelIndexList selectedRowsIdx = this->ui->tableView->selectionModel()
                                          ? this->ui->tableView->selectionModel()->selectedRows()
                                          : QModelIndexList();
        QList<int> selectedRows;
        selectedRows.reserve(selectedRowsIdx.size());
        for (const QModelIndex &idx : selectedRowsIdx)
            selectedRows.append(idx.row());
        std::sort(selectedRows.begin(), selectedRows.end());

        const QModelIndex targetIndex = this->m_contextMenuTargetIndex.isValid()
                                        ? this->m_contextMenuTargetIndex
                                        : this->ui->tableView->currentIndex();

        if (selectedRows.size() > 1)
        {
            QGuiApplication::clipboard()->setText(UIHelper::GetVisibleRowsText(this->ui->tableView, selectedRows));
            return;
        }

        const int row = targetIndex.isValid() ? targetIndex.row() : selectedRows.value(0, -1);
        QGuiApplication::clipboard()->setText(UIHelper::GetVisibleRowText(this->ui->tableView, row));
    }
    else
    {
        if (!this->m_treeView || !this->m_treeView->model())
            return;

        const QModelIndexList selectedRowsIdx = this->m_treeView->selectionModel()
                                                ? this->m_treeView->selectionModel()->selectedRows()
                                                : QModelIndexList();
        const QModelIndex targetIndex = this->m_contextMenuTargetIndex.isValid()
                                        ? this->m_contextMenuTargetIndex
                                        : this->m_treeView->currentIndex();

        auto getTreeRowText = [this](const QModelIndex &rowIdx) -> QString {
            if (!rowIdx.isValid())
                return QString();
            const QAbstractItemModel *model = this->m_treeView->model();
            const QHeaderView *header = this->m_treeView->header();
            QStringList parts;
            const int cols = model->columnCount(rowIdx.parent());
            for (int col = 0; col < cols; ++col)
            {
                if (header && header->isSectionHidden(col))
                    continue;
                const QModelIndex cellIdx = model->index(rowIdx.row(), col, rowIdx.parent());
                parts << model->data(cellIdx, Qt::DisplayRole).toString();
            }
            return parts.join('\t');
        };

        if (selectedRowsIdx.size() > 1)
        {
            QStringList lines;
            for (const QModelIndex &idx : selectedRowsIdx)
                lines << getTreeRowText(idx);
            QGuiApplication::clipboard()->setText(lines.join('\n'));
            return;
        }

        const QModelIndex rowToCopy = targetIndex.isValid() ? targetIndex : selectedRowsIdx.value(0);
        QGuiApplication::clipboard()->setText(getTreeRowText(rowToCopy));
    }
}

QVariant ProcessesWidget::tableSelectionKeyFromProxy(const QModelIndex &proxyKeyIndex) const
{
    const QModelIndex srcIdx = this->m_proxy->mapToSource(proxyKeyIndex);
    if (!srcIdx.isValid())
        return {};
    return this->m_model->data(srcIdx, Qt::UserRole);
}

void ProcessesWidget::copyCellSelectionToClipboard()
{
    if (this->m_viewMode == ViewMode::Table)
    {
        if (!this->ui->tableView || !this->ui->tableView->model())
            return;

        const QModelIndex targetIndex = this->m_contextMenuTargetIndex.isValid()
                                        ? this->m_contextMenuTargetIndex
                                        : this->ui->tableView->currentIndex();
        if (!targetIndex.isValid())
            return;

        QGuiApplication::clipboard()->setText(this->ui->tableView->model()->data(targetIndex, Qt::DisplayRole).toString());
    }
    else
    {
        if (!this->m_treeView || !this->m_treeView->model())
            return;

        const QModelIndex targetIndex = this->m_contextMenuTargetIndex.isValid()
                                        ? this->m_contextMenuTargetIndex
                                        : this->m_treeView->currentIndex();
        if (!targetIndex.isValid())
            return;

        QGuiApplication::clipboard()->setText(this->m_treeView->model()->data(targetIndex, Qt::DisplayRole).toString());
    }
}

void ProcessesWidget::copySelectedPidsToClipboard()
{
    const QList<pid_t> pids = this->selectedPids();
    if (pids.isEmpty())
        return;

    QStringList pidStrings;
    pidStrings.reserve(pids.size());
    for (pid_t pid : pids)
        pidStrings << QString::number(pid);

    QGuiApplication::clipboard()->setText(pidStrings.join(' '));
}

void ProcessesWidget::terminateSelectedProcesses()
{
    this->sendSignalToSelected(SIGTERM);
}

void ProcessesWidget::killSelectedProcesses()
{
    this->sendSignalToSelected(SIGKILL);
}

void ProcessesWidget::promptAndSendCustomSignal()
{
    bool ok = false;
    const int sig = QInputDialog::getInt(
        this,
        tr("Send custom signal"),
        tr("Signal number:"),
        1, 1, 64, 1, &ok);
    if (ok)
        this->sendSignalToSelected(sig);
}

void ProcessesWidget::runNewTask()
{
    RunTaskDialog(this).exec();
}

void ProcessesWidget::openTerminal()
{
    const QString terminal = findTerminalExecutable();
    if (terminal.isEmpty())
    {
        QMessageBox::warning(this, tr("Open terminal failed"), tr("No supported terminal emulator was found on this system."));
        return;
    }

    if (!QProcess::startDetached(terminal, {}))
    {
        QMessageBox::warning(this, tr("Open terminal failed"), tr("Failed to start terminal: %1").arg(terminal));
        return;
    }

    LOG_INFO(QString("Opened terminal via detached process: %1").arg(terminal));
}

void ProcessesWidget::setShowKernelTasks(bool checked)
{
    this->m_proxy->ShowKernelTasks = checked;
    this->m_model->SetShowKernelTasks(checked);
    CFG->ShowKernelTasks = checked;
    this->m_proxy->ApplyFilters();
    if (this->m_viewMode != ViewMode::Table)
    {
        const TreeStateSnapshot treeState = this->captureTreeState();
        this->m_treeModel->SetProcesses(this->filteredProcessesForTree(this->m_lastProcessSnapshot));
        this->restoreTreeStateDeferred(treeState);
    }
    this->updateStatusBar();
    if (this->m_active)
        this->onTimerTick();
    LOG_DEBUG(QString("ShowKernelTasks = %1").arg(checked));
}

void ProcessesWidget::setShowOtherUsersProcesses(bool checked)
{
    this->m_proxy->ShowOtherUsersProcs = checked;
    this->m_model->SetShowOtherUsersProcs(checked);
    CFG->ShowOtherUsersProcs = checked;
    this->m_proxy->ApplyFilters();
    if (this->m_viewMode != ViewMode::Table)
    {
        const TreeStateSnapshot treeState = this->captureTreeState();
        this->m_treeModel->SetProcesses(this->filteredProcessesForTree(this->m_lastProcessSnapshot));
        this->restoreTreeStateDeferred(treeState);
    }
    this->updateStatusBar();
    if (this->m_active)
        this->onTimerTick();
    LOG_DEBUG(QString("ShowOtherUsersProcs = %1").arg(checked));
}

void ProcessesWidget::setShowIcons(bool checked)
{
    CFG->ShowProcessIcons = checked;
    this->applyIconSetting();
    if (this->m_active)
        this->onTimerTick();
    LOG_DEBUG(QString("ShowProcessIcons = %1").arg(checked));
}

// Creates or drops the registry according to the setting and points both models at it.
void ProcessesWidget::applyIconSetting()
{
    if (CFG->ShowProcessIcons && !this->m_appRegistry)
    {
        this->m_appRegistry = new OS::AppRegistry(this);
    }
    else if (!CFG->ShowProcessIcons && this->m_appRegistry)
    {
        delete this->m_appRegistry;
        this->m_appRegistry = nullptr;
    }

    this->m_model->SetAppRegistry(this->m_appRegistry);
    this->m_treeModel->SetAppRegistry(this->m_appRegistry);

    if (this->m_appRegistry && !this->m_lastProcessSnapshot.isEmpty())
    {
        this->m_appRegistry->Annotate(this->m_lastProcessSnapshot);
        if (this->m_viewMode != ViewMode::Table)
        {
            const TreeStateSnapshot treeState = this->captureTreeState();
            this->m_treeModel->SetProcesses(this->filteredProcessesForTree(this->m_lastProcessSnapshot));
            this->restoreTreeStateDeferred(treeState);
        }
        else
        {
            this->m_model->SetProcesses(this->m_lastProcessSnapshot);
        }
    }

    // Rows whose data did not change emit no dataChanged, so repaint to add or drop their icons.
    this->ui->tableView->viewport()->update();
    this->m_treeView->viewport()->update();
}

QList<OS::Process> ProcessesWidget::filteredProcessesForTree(const QList<OS::Process> &processes) const
{
    if (this->m_proxy->ShowKernelTasks && this->m_proxy->ShowOtherUsersProcs)
        return processes;

    const uid_t myUid = ::getuid();
    QList<OS::Process> filtered;
    filtered.reserve(processes.size());
    for (const OS::Process &proc : processes)
    {
        if (!this->m_proxy->ShowKernelTasks && proc.IsKernelThread)
            continue;
        if (!this->m_proxy->ShowOtherUsersProcs && proc.UID != myUid)
            continue;
        filtered.append(proc);
    }
    return filtered;
}

ProcessesWidget::TreeStateSnapshot ProcessesWidget::captureTreeState() const
{
    TreeStateSnapshot snapshot;
    if (!this->m_treeView)
        return snapshot;

    this->captureExpandedTreePids(QModelIndex(), snapshot.ExpandedPids);

    if (QItemSelectionModel *sel = this->m_treeView->selectionModel())
    {
        const QModelIndexList rows = sel->selectedRows(OS::ProcessTreeModel::ColPid);
        for (const QModelIndex &proxyIdx : rows)
        {
            const QModelIndex srcIdx = this->m_treeProxy->mapToSource(proxyIdx);
            if (!srcIdx.isValid())
                continue;

            const pid_t pid = static_cast<pid_t>(this->m_treeModel->data(srcIdx, Qt::UserRole).toLongLong());
            if (pid <= 0)
                continue;

            if (this->m_treeModel->IsGroupIndex(srcIdx))
            {
                if (!snapshot.SelectedGroupPrimaryPids.contains(pid))
                    snapshot.SelectedGroupPrimaryPids.append(pid);
            }
            else
            {
                if (!snapshot.SelectedLeafPids.contains(pid))
                    snapshot.SelectedLeafPids.append(pid);
            }
        }

        const QModelIndex cur = sel->currentIndex();
        if (cur.isValid())
        {
            const QModelIndex src = this->m_treeProxy->mapToSource(cur.sibling(cur.row(), OS::ProcessTreeModel::ColPid));
            if (src.isValid())
            {
                snapshot.CurrentPid = static_cast<pid_t>(this->m_treeModel->data(src, Qt::UserRole).toLongLong());
                snapshot.CurrentIsGroup = this->m_treeModel->IsGroupIndex(src);
            }
        }
    }

    if (QScrollBar *sb = this->m_treeView->verticalScrollBar())
        snapshot.ScrollPos = sb->value();

    return snapshot;
}

void ProcessesWidget::captureExpandedTreePids(const QModelIndex &parentProxy, QSet<pid_t> &expandedPids) const
{
    const int rows = this->m_treeProxy->rowCount(parentProxy);
    for (int r = 0; r < rows; ++r)
    {
        const QModelIndex proxyIdx = this->m_treeProxy->index(r, OS::ProcessTreeModel::ColPid, parentProxy);
        if (!proxyIdx.isValid() || !this->m_treeView->isExpanded(proxyIdx))
            continue;

        const QModelIndex srcIdx = this->m_treeProxy->mapToSource(proxyIdx);
        if (srcIdx.isValid()
            && (this->m_treeModel->GetMode() == OS::ProcessTreeModel::Mode::ProcessHierarchy
                || this->m_treeModel->IsGroupIndex(srcIdx)))
        {
            expandedPids.insert(static_cast<pid_t>(this->m_treeModel->data(srcIdx, Qt::UserRole).toLongLong()));
        }

        this->captureExpandedTreePids(proxyIdx, expandedPids);
    }
}

void ProcessesWidget::restoreExpandedTreePids(const QModelIndex &sourceParent, const QSet<pid_t> &expandedPids)
{
    const int rows = this->m_treeModel->rowCount(sourceParent);
    for (int r = 0; r < rows; ++r)
    {
        const QModelIndex srcIdx = this->m_treeModel->index(r, OS::ProcessTreeModel::ColPid, sourceParent);
        if (!srcIdx.isValid())
            continue;

        const pid_t pid = static_cast<pid_t>(this->m_treeModel->data(srcIdx, Qt::UserRole).toLongLong());
        if (expandedPids.contains(pid))
        {
            const QModelIndex targetSrc = (this->m_treeModel->GetMode() == OS::ProcessTreeModel::Mode::ApplicationGrouped)
                                          ? this->m_treeModel->GroupIndexForPrimaryPid(pid)
                                          : this->m_treeModel->IndexForPid(pid);
            if (targetSrc == srcIdx)
            {
                const QModelIndex proxyIdx = this->m_treeProxy->mapFromSource(srcIdx);
                if (proxyIdx.isValid())
                    this->m_treeView->expand(proxyIdx);
            }
        }

        this->restoreExpandedTreePids(srcIdx, expandedPids);
    }
}

void ProcessesWidget::restoreTreeStateDeferred(const TreeStateSnapshot &snapshot, pid_t pendingSelectPid)
{
    // Defer restoration until the proxy/view settle after model reset/sort.
    QTimer::singleShot(0, this, [this, snapshot, pendingSelectPid]()
    {
        this->restoreExpandedTreePids(QModelIndex(), snapshot.ExpandedPids);

        if (pendingSelectPid > 0 && this->selectProcessInTree(pendingSelectPid))
            return;

        if (QItemSelectionModel *sel = this->m_treeView->selectionModel())
        {
            sel->clearSelection();

            for (pid_t pid : snapshot.SelectedGroupPrimaryPids)
            {
                QModelIndex src = this->m_treeModel->GroupIndexForPrimaryPid(pid);
                if (!src.isValid())
                    src = this->m_treeModel->IndexForPid(pid);
                const QModelIndex proxy = this->m_treeProxy->mapFromSource(src);
                if (proxy.isValid())
                    sel->select(proxy, QItemSelectionModel::Select | QItemSelectionModel::Rows);
            }

            for (pid_t pid : snapshot.SelectedLeafPids)
            {
                const QModelIndex src = this->m_treeModel->IndexForPid(pid);
                const QModelIndex proxy = this->m_treeProxy->mapFromSource(src);
                if (proxy.isValid())
                    sel->select(proxy, QItemSelectionModel::Select | QItemSelectionModel::Rows);
            }

            if (snapshot.CurrentPid > 0)
            {
                QModelIndex src = snapshot.CurrentIsGroup
                                  ? this->m_treeModel->GroupIndexForPrimaryPid(snapshot.CurrentPid)
                                  : this->m_treeModel->IndexForPid(snapshot.CurrentPid);
                if (snapshot.CurrentIsGroup && !src.isValid())
                    src = this->m_treeModel->IndexForPid(snapshot.CurrentPid);
                const QModelIndex proxy = this->m_treeProxy->mapFromSource(src);
                if (proxy.isValid())
                    sel->setCurrentIndex(proxy, QItemSelectionModel::NoUpdate);
            }
        }

        if (QScrollBar *sb = this->m_treeView->verticalScrollBar())
            sb->setValue(snapshot.ScrollPos);
    });
}

QList<pid_t> ProcessesWidget::selectedPids() const
{
    QList<pid_t> pids;
    if (this->m_viewMode == ViewMode::Table)
    {
        const QModelIndexList rows = this->ui->tableView->selectionModel()->selectedRows(OS::ProcessModel::ColPid);
        pids.reserve(rows.size());
        for (const QModelIndex &proxyIdx : rows)
        {
            const QModelIndex srcIdx = this->m_proxy->mapToSource(proxyIdx);
            const QVariant v = this->m_model->data(srcIdx, Qt::UserRole);
            pids.append(static_cast<pid_t>(v.toLongLong()));
        }
    } else if (this->m_treeView && this->m_treeView->selectionModel())
    {
        const QModelIndexList rows = this->m_treeView->selectionModel()->selectedRows(OS::ProcessTreeModel::ColPid);
        for (const QModelIndex &proxyIdx : rows)
        {
            const QModelIndex srcIdx = this->m_treeProxy->mapToSource(proxyIdx);
            pids.append(this->m_treeModel->PidsForIndex(srcIdx));
        }
        QList<pid_t> uniquePids;
        QSet<pid_t> seen;
        for (pid_t pid : pids)
        {
            if (!seen.contains(pid))
            {
                seen.insert(pid);
                uniquePids.append(pid);
            }
        }
        return uniquePids;
    }
    return pids;
}

QList<OS::Process> ProcessesWidget::selectedProcesses() const
{
    const QList<pid_t> pids = this->selectedPids();
    if (pids.isEmpty())
        return {};

    const QList<OS::Process> &all = this->m_lastProcessSnapshot.isEmpty()
                                    ? this->m_model->GetProcesses()
                                    : this->m_lastProcessSnapshot;
    QHash<pid_t, const OS::Process *> byPid;
    byPid.reserve(all.size());
    for (const OS::Process &proc : all)
        byPid.insert(proc.PID, &proc);

    QList<OS::Process> selected;
    selected.reserve(pids.size());
    for (pid_t pid : pids)
    {
        const auto it = byPid.constFind(pid);
        if (it != byPid.cend() && it.value())
            selected.append(*it.value());
    }
    return selected;
}

void ProcessesWidget::sendSignalToSelected(int signal)
{
    const QList<pid_t> pids = this->selectedPids();
    if (pids.isEmpty())
        return;
    const QList<OS::Process> selected = this->selectedProcesses();

    QStringList pidStrings;
    pidStrings.reserve(pids.size());
    for (pid_t pid : pids)
        pidStrings << QString::number(pid);

    const QString signalLabel = OS::ProcessHelper::GetSignalName(signal);
    const QString signalText = signalLabel.isEmpty() ? QString::number(signal) : signalLabel;

    QString body;
    if (pids.size() == 1)
    {
        body = tr("You are about to send signal %1 to process PID %2.\n\n"
                  "Do you want to continue?")
                   .arg(signalText, pidStrings.first());
    } else
    {
        body = tr("You are about to send signal %1 to %2 selected processes.\n"
                  "This will affect all selected processes.\n\n"
                  "PIDs: %3\n\n"
                  "Do you want to continue?")
                   .arg(signalText, QString::number(pids.size()), pidStrings.join(", "));
    }

    if (!CFG->IsSuperuser)
    {
        bool targetsOtherUser = false;
        QStringList otherUsers;
        for (const OS::Process &proc : selected)
        {
            if (proc.UID == CFG->EUID)
                continue;
            targetsOtherUser = true;
            if (!proc.User.isEmpty() && !otherUsers.contains(proc.User))
                otherUsers.append(proc.User);
        }

        if (targetsOtherUser)
        {
            const QString userHint = otherUsers.isEmpty()
                                     ? QString()
                                     : tr("\nTarget owners: %1").arg(otherUsers.join(", "));
            body += tr("\n\nWarning: one or more selected processes are owned by another user. "
                       "This application is running without superuser privileges, so this signal will most likely be rejected and nothing will happen.")
                    + userHint;
        }
    }

    const QMessageBox::StandardButton answer = QMessageBox::warning(this, tr("Confirm Signal"), body, QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    if (answer != QMessageBox::Yes)
        return;

    QStringList errors;
    for (pid_t pid : pids)
    {
        QString err;
        if (!OS::ProcessHelper::SendSignal(pid, signal, err))
        {
            LOG_WARN(err);
            errors << err;
        } else
        {
            LOG_INFO(QString("Sent %1 to PID %2").arg(OS::ProcessHelper::GetSignalName(signal)).arg(pid));
        }
    }

    if (!errors.isEmpty())
    {
        QMessageBox::warning(this, tr("Signal failed"), errors.join('\n'));
    }
}

void ProcessesWidget::reniceSelected()
{
    const QList<pid_t> pids = this->selectedPids();
    if (pids.isEmpty())
        return;

    bool ok;
    const int nice = QInputDialog::getInt(this, tr("Change priority"), tr("Nice value (-20 = highest priority, 19 = lowest):"), 0, -20, 19, 1, &ok);
    if (!ok)
        return;

    QStringList errors;
    for (pid_t pid : pids)
    {
        QString err;
        if (!OS::ProcessHelper::Renice(pid, nice, err))
        {
            LOG_WARN(err);
            errors << err;
        } else
        {
            LOG_INFO(QString("Reniced PID %1 to nice=%2").arg(pid).arg(nice));
        }
    }

    if (!errors.isEmpty())
    {
        QMessageBox::warning(this, tr("Renice failed"), errors.join('\n'));
    }
}

QString ProcessesWidget::findTerminalExecutable()
{
    static const QStringList terminalCandidates {
        "xdg-terminal-exec",
        "x-terminal-emulator",
        "kgx",
        "gnome-terminal",
        "konsole",
        "xfce4-terminal",
        "mate-terminal",
        "lxterminal",
        "tilix",
        "kitty",
        "alacritty",
        "urxvt",
        "terminator",
        "xterm"
    };
    static const QStringList trustedPrefixes {
        // FHS:
        "/usr/bin/",
        "/bin/",
        "/sbin/",
        "/usr/sbin/",
        // NixOS/Home-manager:
        "/nix/store/"
    };

    for (const QString &candidate : terminalCandidates)
    {
        const QString exe = QStandardPaths::findExecutable(candidate);
        if (!exe.isEmpty())
        {
            const QString canonical = QFileInfo(exe).canonicalFilePath();
            if (canonical.isEmpty())
                continue;

            for (const QString &prefix : trustedPrefixes)
            {
                if (canonical.startsWith(prefix))
                    return canonical;
            }
        }
    }

    return {};
}
