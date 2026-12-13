QT       += core gui dbus

greaterThan(QT_MAJOR_VERSION, 4): QT += widgets

CONFIG += c++17
TARGET = tux-manager

isEmpty(TUX_MANAGER_VERSION): TUX_MANAGER_VERSION = $$(TUX_MANAGER_VERSION)
!isEmpty(TUX_MANAGER_VERSION) {
    DEFINES += "TUX_MANAGER_VERSION_STRING=\\\"$$TUX_MANAGER_VERSION\\\""
}

isEmpty(TUX_MANAGER_GITHUB_REPO): TUX_MANAGER_GITHUB_REPO = $$(TUX_MANAGER_GITHUB_REPO)
!isEmpty(TUX_MANAGER_GITHUB_REPO) {
    DEFINES += "TUX_MANAGER_GITHUB_REPO=\\\"$$TUX_MANAGER_GITHUB_REPO\\\""
}

# You can make your code fail to compile if it uses deprecated APIs.
# In order to do so, uncomment the following line.
#DEFINES += QT_DISABLE_DEPRECATED_BEFORE=0x060000    # disables all the APIs deprecated before Qt 6.0.0

SOURCES += \
    aboutdialog.cpp \
    colorschemedialog.cpp \
    colorscheme.cpp \
    i18n.cpp \
    main.cpp \
    mainwindow.cpp \
    metrics.cpp \
    misc.cpp \
    system/cpu.cpp \
    system/gpu.cpp \
    system/gpu/amdsmibackend.cpp \
    system/gpu/drmbackend.cpp \
    system/gpu/intelsysmanbackend.cpp \
    system/gpu/nvmlbackend.cpp \
    system/npu.cpp \
    system/battery.cpp \
    system/kernel.cpp \
    system/memory.cpp \
    system/network.cpp \
    system/storage.cpp \
    system/swap.cpp \
    ui/widgetstyle.cpp \
    ui/uihelper.cpp \
    configuration.cpp \
    logger.cpp \
    processeswidget.cpp \
    performancewidget.cpp \
    runtaskdialog.cpp \
    updater.cpp \
    userswidget.cpp \
    serviceswidget.cpp \
    sensors.cpp \
    sensorswidget.cpp \
    settingswidget.cpp \
    os/appregistry.cpp \
    os/nethelper.cpp \
    os/proc.cpp \
    os/process.cpp \
    os/processnetworkmonitor.cpp \
    os/processrefreshservice.cpp \
    os/processtreemodel.cpp \
    os/processmodel.cpp \
    os/processfilterproxy.cpp \
    os/processhelper.cpp \
    os/service.cpp \
    os/servicemodel.cpp \
    os/servicefilterproxy.cpp \
    os/servicehelper.cpp \
    perf/graphwidget.cpp \
    perf/sidepanelitem.cpp \
    perf/sidepanel.cpp \
    perf/sidepanelgroup.cpp \
    perf/sidepanelorderdialog.cpp \
    perf/cpugrapharea.cpp \
    perf/cpudetailwidget.cpp \
    perf/diskdetailwidget.cpp \
    perf/networkdetailwidget.cpp \
    perf/gpudetailwidget.cpp \
    perf/npudetailwidget.cpp \
    perf/batterydetailwidget.cpp \
    perf/swapgrapharea.cpp \
    perf/swapdetailwidget.cpp \
    perf/memorybar.cpp \
    perf/memorydetailwidget.cpp \
    system/smartreader.cpp \
    perf/smartdatadialog.cpp

HEADERS += \
    aboutdialog.h \
    colorschemedialog.h \
    colorscheme.h \
    globals.h \
    i18n.h \
    mainwindow.h \
    metrics.h \
    misc.h \
    system/cpu.h \
    system/gpu.h \
    system/gpu/amdsmibackend.h \
    system/gpu/drmbackend.h \
    system/gpu/intelsysmanbackend.h \
    system/gpu/nvmlbackend.h \
    system/npu.h \
    system/battery.h \
    system/kernel.h \
    system/memory.h \
    system/network.h \
    system/storage.h \
    system/swap.h \
    ui/widgetstyle.h \
    ui/uihelper.h \
    configuration.h \
    historybuffer.h \
    logger.h \
    processeswidget.h \
    performancewidget.h \
    runtaskdialog.h \
    updater.h \
    userswidget.h \
    serviceswidget.h \
    sensors.h \
    sensorswidget.h \
    settingswidget.h \
    os/appregistry.h \
    os/nethelper.h \
    os/proc.h \
    os/process.h \
    os/processnetworkmonitor.h \
    os/processrefreshservice.h \
    os/processtreemodel.h \
    os/processmodel.h \
    os/processfilterproxy.h \
    os/processhelper.h \
    os/service.h \
    os/servicemodel.h \
    os/servicefilterproxy.h \
    os/servicehelper.h \
    perf/graphwidget.h \
    perf/sidepanelitem.h \
    perf/sidepanel.h \
    perf/sidepanelgroup.h \
    perf/sidepanelorderdialog.h \
    perf/cpugrapharea.h \
    perf/cpudetailwidget.h \
    perf/diskdetailwidget.h \
    perf/networkdetailwidget.h \
    perf/gpudetailwidget.h \
    perf/npudetailwidget.h \
    perf/batterydetailwidget.h \
    perf/swapgrapharea.h \
    perf/swapdetailwidget.h \
    perf/memorybar.h \
    perf/memorydetailwidget.h \
    system/smartreader.h \
    perf/smartdatadialog.h

FORMS += \
    aboutdialog.ui \
    colorschemedialog.ui \
    mainwindow.ui \
    processeswidget.ui \
    performancewidget.ui \
    runtaskdialog.ui \
    userswidget.ui \
    serviceswidget.ui \
    sensorswidget.ui \
    perf/sidepanelorderdialog.ui \
    perf/cpudetailwidget.ui \
    perf/diskdetailwidget.ui \
    perf/networkdetailwidget.ui \
    perf/gpudetailwidget.ui \
    perf/npudetailwidget.ui \
    perf/batterydetailwidget.ui \
    perf/swapdetailwidget.ui \
    perf/memorydetailwidget.ui \
    perf/smartdatadialog.ui

RESOURCES += \
    resources.qrc

# ── Translations ──────────────────────────────────────────────────────────────
# Qt Linguist machinery: the .ts files in TRANSLATIONS are compiled into .qm at
# build time (lrelease) and embedded into the binary under :/i18n/. That keeps
# the translations working no matter where the application is installed from.
TRANSLATIONS += \
    translations/tux-manager_zh_CN.ts \
    translations/tux-manager_cs_CZ.ts

exists($$[QT_INSTALL_BINS]/lrelease)|exists(/usr/bin/lrelease-qt6) {
    CONFIG += lrelease embed_translations
}

# Default rules for deployment.
qnx: target.path = /tmp/$${TARGET}/bin
else: unix:!android: target.path = /opt/$${TARGET}/bin
!isEmpty(target.path): INSTALLS += target
