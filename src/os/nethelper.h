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

#ifndef OS_NETHELPER_H
#define OS_NETHELPER_H

#include <QHash>
#include <QSet>
#include <QString>
#include <QtGlobal>

#include <array>
#include <cstddef>
#include <cstdint>
#include <sys/types.h>

namespace OS
{
    struct NetByteCounters
    {
        quint64 RxBytes { 0 };
        quint64 TxBytes { 0 };
    };

    class NetHelper
    {
        public:
            struct TcpSocketCounters
            {
                quint64 Inode         { 0 };
                quint64 BytesReceived { 0 };
                quint64 BytesSent     { 0 };
                uid_t   Uid           { 0 };
            };

            struct SocketEndpointKey
            {
                uint8_t                 Family     { 0 };
                uint8_t                 Protocol   { 0 };
                uint16_t                LocalPort  { 0 };
                uint16_t                RemotePort { 0 };
                std::array<uint8_t, 16> LocalIp    {};
                std::array<uint8_t, 16> RemoteIp   {};

                bool operator==(const SocketEndpointKey &other) const;
            };

            struct UdpLocalKey
            {
                uint8_t                 Family    { 0 };
                uint16_t                LocalPort { 0 };
                std::array<uint8_t, 16> LocalIp   {};

                bool operator==(const UdpLocalKey &other) const;
            };

            struct UdpWildcardKey
            {
                uint8_t  Family    { 0 };
                uint16_t LocalPort { 0 };

                bool operator==(const UdpWildcardKey &other) const;
            };

            struct ParsedPacket
            {
                uint8_t                 Family     { 0 };
                uint8_t                 Protocol   { 0 };
                bool                    IsOutgoing { false };
                uint16_t                LocalPort  { 0 };
                uint16_t                RemotePort { 0 };
                uint32_t                WireBytes  { 0 };
                std::array<uint8_t, 16> LocalIp    {};
                std::array<uint8_t, 16> RemoteIp   {};
            };

            struct SocketEndpointTable
            {
                QHash<SocketEndpointKey, quint64> Exact;
                QHash<UdpLocalKey, quint64>       UdpLocal;
                QHash<UdpWildcardKey, quint64>    UdpWildcard;

                void Clear();
                void CollectInodes(QSet<quint64> &outInodes) const;
                quint64 LookupInode(const ParsedPacket &pkt) const;
            };

            static bool IsLoopbackV4(quint32 addrBe);
            static bool IsLoopbackV6(const quint8 addr[16]);

            static bool QueryTcpCounters(QHash<quint64, TcpSocketCounters> &out);
            static bool QuerySocketEndpoints(SocketEndpointTable &out);
            static void ScanProcSocketInodes(QHash<quint64, pid_t> &inodeToPid,
                                             const QSet<quint64> *filterInodes,
                                             bool isSuperuser,
                                             uid_t effectiveUid,
                                             QSet<pid_t> *permissionDeniedPids);
            static bool ParseL3Packet(uint16_t ethProtoHostOrder,
                                      uint8_t pktType,
                                      const uint8_t *data,
                                      size_t capLen,
                                      uint32_t wireLen,
                                      ParsedPacket &out);
            static quint64 LookupSocketInode(const SocketEndpointTable &table, const ParsedPacket &pkt);
            static qint64 MonotonicMs();
    };

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    size_t qHash(const NetHelper::SocketEndpointKey &key, size_t seed = 0);
    size_t qHash(const NetHelper::UdpLocalKey &key, size_t seed = 0);
    size_t qHash(const NetHelper::UdpWildcardKey &key, size_t seed = 0);
#else
    uint qHash(const NetHelper::SocketEndpointKey &key, uint seed = 0);
    uint qHash(const NetHelper::UdpLocalKey &key, uint seed = 0);
    uint qHash(const NetHelper::UdpWildcardKey &key, uint seed = 0);
#endif

    class NetHelperCollector
    {
        public:
            NetHelperCollector() = default;
            ~NetHelperCollector();

            NetHelperCollector(const NetHelperCollector &) = delete;
            NetHelperCollector &operator=(const NetHelperCollector &) = delete;

            bool Open(int *outErrno = nullptr, QString *outError = nullptr);
            void Close();
            bool IsOpen() const { return this->m_fd >= 0; }
            int SocketFd() const { return this->m_fd; }

            void ProcessPackets();
            void DrainAccumulated(QHash<pid_t, NetByteCounters> &outDeltas);
            void ClearAccumulated();

        private:
            struct InodeCacheEntry
            {
                pid_t  Pid        { 0 };
                qint64 LastSeenMs { 0 };
            };

            int                             m_fd { -1 };
            unsigned int                    m_loIfIndex { 0 };
            bool                            m_usingRing { false };
            uint8_t                        *m_ring { nullptr };
            size_t                          m_ringSize { 0 };
            unsigned int                    m_ringIdx { 0 };
            NetHelper::SocketEndpointTable  m_endpoints;
            QHash<quint64, InodeCacheEntry> m_inodeCache;
            QHash<pid_t, NetByteCounters>   m_accumulated;
            qint64                          m_lastEndpointRefreshMs { 0 };
            qint64                          m_lastMissRefreshMs { 0 };

            void refreshTables(qint64 nowMs);
            void processRingPackets(qint64 nowMs);
            void processRecvPackets(qint64 nowMs);
            void attributePacket(const NetHelper::ParsedPacket &pkt, qint64 nowMs);
    };

    int RunNetworkHelperMain();
} // namespace OS

#endif // OS_NETHELPER_H
