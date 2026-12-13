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

#include "nethelper.h"

#include <QByteArray>
#include <QHashFunctions>
#include <QVector>

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sock_diag.h>
#include <linux/tcp.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

using namespace OS;

namespace
{
    constexpr unsigned int TPACKET_BLOCK_SIZE = 65536U;
    constexpr unsigned int TPACKET_FRAME_SIZE = 256U;
    constexpr unsigned int TPACKET_BLOCK_NR   = 32U;
    constexpr unsigned int TPACKET_FRAME_NR   = 8192U;
    constexpr unsigned int TPACKET_FRAMES_PER_BLOCK = TPACKET_BLOCK_SIZE / TPACKET_FRAME_SIZE;

    constexpr qint64 ENDPOINT_REFRESH_MS = 500;
    constexpr qint64 MISS_REFRESH_MIN_MS = 100;
    constexpr qint64 INODE_TTL_MS        = 5000;
    constexpr qint64 HELPER_EMIT_MS      = 250;

    volatile sig_atomic_t g_netHelperStopRequested = 0;

    void netHelperSignalHandler(int)
    {
        g_netHelperStopRequested = 1;
    }

    std::array<uint8_t, 16> makeIpv4Mapped(const std::array<uint8_t, 16> &ipv4Bytes)
    {
        std::array<uint8_t, 16> mapped {};
        mapped[10] = 0xFF;
        mapped[11] = 0xFF;
        std::memcpy(mapped.data() + 12, ipv4Bytes.data(), 4);
        return mapped;
    }

    std::array<uint8_t, 16> diagAddrToArray(uint8_t family, const __be32 addr[4])
    {
        std::array<uint8_t, 16> out {};
        if (family == AF_INET)
            std::memcpy(out.data(), addr, 4);
        else if (family == AF_INET6)
            std::memcpy(out.data(), addr, 16);
        return out;
    }

    bool isUnspecifiedIp(uint8_t family, const std::array<uint8_t, 16> &ip)
    {
        const size_t count = (family == AF_INET) ? 4U : 16U;
        for (size_t i = 0; i < count; ++i)
        {
            if (ip[i] != 0)
                return false;
        }
        return true;
    }

    bool isDiagLoopback(uint8_t family, const __be32 addr[4])
    {
        if (family == AF_INET)
            return NetHelper::IsLoopbackV4(addr[0]);
        if (family == AF_INET6)
            return NetHelper::IsLoopbackV6(reinterpret_cast<const quint8 *>(addr));
        return false;
    }

    int openInetDiagSocket()
    {
        const int fd = ::socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_INET_DIAG);
        if (fd < 0)
            return -1;

        struct timeval tv {};
        tv.tv_sec = 0;
        tv.tv_usec = 500000;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        const int rcvBuf = 65536;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBuf, sizeof(rcvBuf));
        return fd;
    }

    bool isIpv6UnsupportedError(int errCode)
    {
        return errCode == EAFNOSUPPORT || errCode == ENOENT || errCode == EOPNOTSUPP || errCode == EPROTONOSUPPORT;
    }

    template <typename Callback>
    bool queryInetDiagFamily(int nlFd,
                             uint32_t seq,
                             uint8_t family,
                             uint8_t protocol,
                             uint8_t extMask,
                             uint32_t statesMask,
                             Callback &&onMsg,
                             int *outErr = nullptr)
    {
        if (outErr)
            *outErr = 0;

        struct
        {
            struct nlmsghdr      nlh;
            struct inet_diag_req_v2 req;
        } reqMsg {};

        reqMsg.nlh.nlmsg_len = sizeof(reqMsg);
        reqMsg.nlh.nlmsg_type = SOCK_DIAG_BY_FAMILY;
        reqMsg.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
        reqMsg.nlh.nlmsg_seq = seq;
        reqMsg.req.sdiag_family = family;
        reqMsg.req.sdiag_protocol = protocol;
        reqMsg.req.idiag_ext = extMask;
        reqMsg.req.idiag_states = statesMask;

        struct sockaddr_nl kernelAddr {};
        kernelAddr.nl_family = AF_NETLINK;

        ssize_t sent = -1;
        do
        {
            sent = ::sendto(nlFd,
                            &reqMsg,
                            sizeof(reqMsg),
                            0,
                            reinterpret_cast<const struct sockaddr *>(&kernelAddr),
                            sizeof(kernelAddr));
        } while (sent < 0 && errno == EINTR);

        if (sent < 0)
        {
            if (outErr)
                *outErr = errno;
            return false;
        }

        QByteArray recvBuf(65536, Qt::Uninitialized);
        bool done = false;
        while (!done)
        {
            ssize_t bytesRead = -1;
            do
            {
                bytesRead = ::recv(nlFd, recvBuf.data(), static_cast<size_t>(recvBuf.size()), 0);
            } while (bytesRead < 0 && errno == EINTR);

            if (bytesRead < 0)
            {
                if (outErr)
                    *outErr = errno;
                return false;
            }
            if (bytesRead == 0)
                break;

            const char *ptr = recvBuf.constData();
            size_t remaining = static_cast<size_t>(bytesRead);

            while (remaining >= sizeof(struct nlmsghdr))
            {
                const auto *nlh = reinterpret_cast<const struct nlmsghdr *>(ptr);
                if (nlh->nlmsg_len < sizeof(struct nlmsghdr) || nlh->nlmsg_len > remaining)
                    break;

                if (nlh->nlmsg_type == NLMSG_DONE)
                {
                    done = true;
                    break;
                }

                if (nlh->nlmsg_type == NLMSG_ERROR)
                {
                    if (nlh->nlmsg_len >= NLMSG_LENGTH(sizeof(struct nlmsgerr)))
                    {
                        const auto *err = reinterpret_cast<const struct nlmsgerr *>(NLMSG_DATA(nlh));
                        if (err->error < 0)
                        {
                            if (outErr)
                                *outErr = -err->error;
                            return false;
                        }
                    }
                }
                else if (nlh->nlmsg_type == SOCK_DIAG_BY_FAMILY
                         && nlh->nlmsg_len >= NLMSG_LENGTH(sizeof(struct inet_diag_msg)))
                {
                    const auto *diag = reinterpret_cast<const struct inet_diag_msg *>(NLMSG_DATA(nlh));
                    const size_t attrBytes = static_cast<size_t>(nlh->nlmsg_len) - NLMSG_LENGTH(sizeof(struct inet_diag_msg));
                    const char *attrBase = reinterpret_cast<const char *>(diag + 1);
                    onMsg(diag, attrBase, attrBytes);
                }

                const size_t alignedLen = NLMSG_ALIGN(nlh->nlmsg_len);
                if (alignedLen >= remaining)
                    break;
                ptr += alignedLen;
                remaining -= alignedLen;
            }
        }

        return true;
    }

    bool parseSocketInodeLink(const char *buf, ssize_t len, quint64 &outInode)
    {
        // Minimum form is "socket:[0]" (10 bytes)
        if (len < 10 || std::memcmp(buf, "socket:[", 8) != 0 || buf[len - 1] != ']')
            return false;

        quint64 val = 0;
        for (ssize_t i = 8; i < len - 1; ++i)
        {
            const char ch = buf[i];
            if (ch < '0' || ch > '9')
                return false;
            val = val * 10ULL + static_cast<quint64>(ch - '0');
        }
        outInode = val;
        return val > 0;
    }

    bool parsePidName(const char *name, pid_t &outPid)
    {
        if (!name || name[0] < '1' || name[0] > '9')
            return false;

        qint64 val = 0;
        for (const char *p = name; *p != '\0'; ++p)
        {
            if (*p < '0' || *p > '9')
                return false;
            val = val * 10 + (*p - '0');
            if (val > 0x7FFFFFFFLL)
                return false;
        }
        outPid = static_cast<pid_t>(val);
        return outPid > 0;
    }

    void writeHelperError(int errNo, const QString &errStr)
    {
        if (errNo == EPERM || errNo == EACCES)
        {
            std::printf("ERR permission_denied\n");
        }
        else
        {
            const QByteArray utf8 = errStr.toUtf8();
            std::printf("ERR %s\n", utf8.isEmpty() ? "unknown_error" : utf8.constData());
        }
        std::fflush(stdout);
    }

    void flushHelperFrame(NetHelperCollector &collector, qint64 elapsedMs)
    {
        QHash<pid_t, NetByteCounters> deltas;
        collector.DrainAccumulated(deltas);

        std::printf("BEGIN %lld\n", static_cast<long long>(elapsedMs));
        for (auto it = deltas.cbegin(); it != deltas.cend(); ++it)
        {
            if (it.value().RxBytes == 0 && it.value().TxBytes == 0)
                continue;
            std::printf("%d %llu %llu\n",
                        static_cast<int>(it.key()),
                        static_cast<unsigned long long>(it.value().RxBytes),
                        static_cast<unsigned long long>(it.value().TxBytes));
        }
        std::printf("END\n");
        std::fflush(stdout);
    }
} // namespace

bool NetHelper::SocketEndpointKey::operator==(const SocketEndpointKey &other) const
{
    return this->Family == other.Family
        && this->Protocol == other.Protocol
        && this->LocalPort == other.LocalPort
        && this->RemotePort == other.RemotePort
        && this->LocalIp == other.LocalIp
        && this->RemoteIp == other.RemoteIp;
}

bool NetHelper::UdpLocalKey::operator==(const UdpLocalKey &other) const
{
    return this->Family == other.Family
        && this->LocalPort == other.LocalPort
        && this->LocalIp == other.LocalIp;
}

bool NetHelper::UdpWildcardKey::operator==(const UdpWildcardKey &other) const
{
    return this->Family == other.Family
        && this->LocalPort == other.LocalPort;
}

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
size_t OS::qHash(const NetHelper::SocketEndpointKey &key, size_t seed)
#else
uint OS::qHash(const NetHelper::SocketEndpointKey &key, uint seed)
#endif
{
    auto h = ::qHash(key.Family, seed);
    h = ::qHash(key.Protocol, h);
    h = ::qHash(key.LocalPort, h);
    h = ::qHash(key.RemotePort, h);
    h = ::qHashBits(key.LocalIp.data(), key.LocalIp.size(), h);
    return ::qHashBits(key.RemoteIp.data(), key.RemoteIp.size(), h);
}

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
size_t OS::qHash(const NetHelper::UdpLocalKey &key, size_t seed)
#else
uint OS::qHash(const NetHelper::UdpLocalKey &key, uint seed)
#endif
{
    auto h = ::qHash(key.Family, seed);
    h = ::qHash(key.LocalPort, h);
    return ::qHashBits(key.LocalIp.data(), key.LocalIp.size(), h);
}

#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
size_t OS::qHash(const NetHelper::UdpWildcardKey &key, size_t seed)
#else
uint OS::qHash(const NetHelper::UdpWildcardKey &key, uint seed)
#endif
{
    auto h = ::qHash(key.Family, seed);
    return ::qHash(key.LocalPort, h);
}

void NetHelper::SocketEndpointTable::Clear()
{
    this->Exact.clear();
    this->UdpLocal.clear();
    this->UdpWildcard.clear();
}

void NetHelper::SocketEndpointTable::CollectInodes(QSet<quint64> &outInodes) const
{
    outInodes.clear();
    outInodes.reserve(this->Exact.size() + this->UdpLocal.size() + this->UdpWildcard.size());
    for (auto it = this->Exact.cbegin(); it != this->Exact.cend(); ++it)
        outInodes.insert(it.value());
    for (auto it = this->UdpLocal.cbegin(); it != this->UdpLocal.cend(); ++it)
        outInodes.insert(it.value());
    for (auto it = this->UdpWildcard.cbegin(); it != this->UdpWildcard.cend(); ++it)
        outInodes.insert(it.value());
}

quint64 NetHelper::SocketEndpointTable::LookupInode(const ParsedPacket &pkt) const
{
    SocketEndpointKey exactKey;
    exactKey.Family = pkt.Family;
    exactKey.Protocol = pkt.Protocol;
    exactKey.LocalPort = pkt.LocalPort;
    exactKey.RemotePort = pkt.RemotePort;
    exactKey.LocalIp = pkt.LocalIp;
    exactKey.RemoteIp = pkt.RemoteIp;

    auto exactIt = this->Exact.constFind(exactKey);
    if (exactIt != this->Exact.cend() && exactIt.value() != 0)
        return exactIt.value();

    std::array<uint8_t, 16> mappedLocal {};
    if (pkt.Family == AF_INET)
    {
        mappedLocal = makeIpv4Mapped(pkt.LocalIp);
        SocketEndpointKey mappedKey;
        mappedKey.Family = AF_INET6;
        mappedKey.Protocol = pkt.Protocol;
        mappedKey.LocalPort = pkt.LocalPort;
        mappedKey.RemotePort = pkt.RemotePort;
        mappedKey.LocalIp = mappedLocal;
        mappedKey.RemoteIp = makeIpv4Mapped(pkt.RemoteIp);

        exactIt = this->Exact.constFind(mappedKey);
        if (exactIt != this->Exact.cend() && exactIt.value() != 0)
            return exactIt.value();
    }

    if (pkt.Protocol == IPPROTO_UDP)
    {
        UdpLocalKey localKey;
        localKey.Family = pkt.Family;
        localKey.LocalPort = pkt.LocalPort;
        localKey.LocalIp = pkt.LocalIp;

        auto localIt = this->UdpLocal.constFind(localKey);
        if (localIt != this->UdpLocal.cend() && localIt.value() != 0)
            return localIt.value();

        if (pkt.Family == AF_INET)
        {
            UdpLocalKey mappedLocalKey;
            mappedLocalKey.Family = AF_INET6;
            mappedLocalKey.LocalPort = pkt.LocalPort;
            mappedLocalKey.LocalIp = mappedLocal;

            localIt = this->UdpLocal.constFind(mappedLocalKey);
            if (localIt != this->UdpLocal.cend() && localIt.value() != 0)
                return localIt.value();
        }

        UdpWildcardKey wildcardKey;
        wildcardKey.Family = pkt.Family;
        wildcardKey.LocalPort = pkt.LocalPort;

        auto wildIt = this->UdpWildcard.constFind(wildcardKey);
        if (wildIt != this->UdpWildcard.cend() && wildIt.value() != 0)
            return wildIt.value();

        if (pkt.Family == AF_INET)
        {
            UdpWildcardKey dualStackWildcard;
            dualStackWildcard.Family = AF_INET6;
            dualStackWildcard.LocalPort = pkt.LocalPort;

            wildIt = this->UdpWildcard.constFind(dualStackWildcard);
            if (wildIt != this->UdpWildcard.cend() && wildIt.value() != 0)
                return wildIt.value();
        }
    }

    return 0;
}

bool NetHelper::IsLoopbackV4(quint32 addrBe)
{
    return (ntohl(addrBe) >> 24) == 127U;
}

bool NetHelper::IsLoopbackV6(const quint8 addr[16])
{
    if (!addr)
        return false;

    bool allZeroPrefix15 = true;
    for (int i = 0; i < 15; ++i)
    {
        if (addr[i] != 0)
        {
            allZeroPrefix15 = false;
            break;
        }
    }
    if (allZeroPrefix15 && addr[15] == 1)
        return true;

    for (int i = 0; i < 10; ++i)
    {
        if (addr[i] != 0)
            return false;
    }
    if (addr[10] != 0xFF || addr[11] != 0xFF)
        return false;

    quint32 v4Be = 0;
    std::memcpy(&v4Be, addr + 12, 4);
    return IsLoopbackV4(v4Be);
}

bool NetHelper::QueryTcpCounters(QHash<quint64, TcpSocketCounters> &out)
{
    out.clear();

    const int nlFd = openInetDiagSocket();
    if (nlFd < 0)
        return false;

    static constexpr uint32_t ACTIVE_TCP_STATES = ~((1U << 10) | (1U << 7));
    static constexpr uint8_t INFO_EXT = static_cast<uint8_t>(1U << (INET_DIAG_INFO - 1));

    auto handleDiag = [&out](const struct inet_diag_msg *diag, const char *attrBase, size_t attrBytes)
    {
        const quint64 inode = static_cast<quint64>(diag->idiag_inode);
        if (inode == 0)
            return;

        if (isDiagLoopback(diag->idiag_family, diag->id.idiag_src)
            || isDiagLoopback(diag->idiag_family, diag->id.idiag_dst))
        {
            return;
        }

        TcpSocketCounters counters;
        counters.Inode = inode;
        counters.Uid = static_cast<uid_t>(diag->idiag_uid);

        const char *attrPtr = attrBase;
        size_t attrRemaining = attrBytes;
        while (attrRemaining >= sizeof(struct rtattr))
        {
            const auto *attr = reinterpret_cast<const struct rtattr *>(attrPtr);
            if (attr->rta_len < sizeof(struct rtattr) || attr->rta_len > attrRemaining)
                break;

            if (attr->rta_type == INET_DIAG_INFO)
            {
                const size_t payloadLen = static_cast<size_t>(RTA_PAYLOAD(attr));
                struct tcp_info info {};
                const size_t copyLen = qMin(sizeof(info), payloadLen);
                std::memcpy(&info, RTA_DATA(attr), copyLen);

                if (payloadLen >= offsetof(struct tcp_info, tcpi_bytes_received) + sizeof(info.tcpi_bytes_received))
                    counters.BytesReceived = static_cast<quint64>(info.tcpi_bytes_received);
                if (payloadLen >= offsetof(struct tcp_info, tcpi_bytes_sent) + sizeof(info.tcpi_bytes_sent))
                    counters.BytesSent = static_cast<quint64>(info.tcpi_bytes_sent);
            }

            const size_t alignedLen = RTA_ALIGN(attr->rta_len);
            if (alignedLen >= attrRemaining)
                break;
            attrPtr += alignedLen;
            attrRemaining -= alignedLen;
        }

        out.insert(inode, counters);
    };

    int err4 = 0;
    const bool ok4 = queryInetDiagFamily(nlFd, 1U, AF_INET, IPPROTO_TCP, INFO_EXT, ACTIVE_TCP_STATES, handleDiag, &err4);
    int err6 = 0;
    const bool ok6 = queryInetDiagFamily(nlFd, 2U, AF_INET6, IPPROTO_TCP, INFO_EXT, ACTIVE_TCP_STATES, handleDiag, &err6);

    ::close(nlFd);
    return ok4 && (ok6 || isIpv6UnsupportedError(err6));
}

bool NetHelper::QuerySocketEndpoints(SocketEndpointTable &out)
{
    out.Clear();

    const int nlFd = openInetDiagSocket();
    if (nlFd < 0)
        return false;

    static constexpr uint32_t ACTIVE_TCP_STATES = ~((1U << 10) | (1U << 7));
    static constexpr uint32_t ALL_UDP_STATES    = ~0U;

    uint32_t seq = 1U;
    auto queryProto = [&](uint8_t family, uint8_t protocol, uint32_t states, int *outErr) -> bool
    {
        return queryInetDiagFamily(nlFd,
                                   seq++,
                                   family,
                                   protocol,
                                   0U,
                                   states,
                                   [&out, protocol](const struct inet_diag_msg *diag, const char *, size_t)
        {
            const quint64 inode = static_cast<quint64>(diag->idiag_inode);
            if (inode == 0)
                return;

            const uint8_t fam = diag->idiag_family;
            if (fam != AF_INET && fam != AF_INET6)
                return;

            if (isDiagLoopback(fam, diag->id.idiag_src) || isDiagLoopback(fam, diag->id.idiag_dst))
                return;

            const uint16_t localPort = ntohs(diag->id.idiag_sport);
            const uint16_t remotePort = ntohs(diag->id.idiag_dport);
            const std::array<uint8_t, 16> localIp = diagAddrToArray(fam, diag->id.idiag_src);
            const std::array<uint8_t, 16> remoteIp = diagAddrToArray(fam, diag->id.idiag_dst);

            if (protocol == IPPROTO_TCP || remotePort != 0)
            {
                SocketEndpointKey key;
                key.Family = fam;
                key.Protocol = protocol;
                key.LocalPort = localPort;
                key.RemotePort = remotePort;
                key.LocalIp = localIp;
                key.RemoteIp = remoteIp;
                out.Exact.insert(key, inode);
            }
            else if (protocol == IPPROTO_UDP && localPort != 0)
            {
                if (isUnspecifiedIp(fam, localIp))
                {
                    UdpWildcardKey wKey;
                    wKey.Family = fam;
                    wKey.LocalPort = localPort;
                    out.UdpWildcard.insert(wKey, inode);
                }
                else
                {
                    UdpLocalKey lKey;
                    lKey.Family = fam;
                    lKey.LocalPort = localPort;
                    lKey.LocalIp = localIp;
                    out.UdpLocal.insert(lKey, inode);
                }
            }
        },
        outErr);
    };

    int errTcp4 = 0;
    const bool okTcp4 = queryProto(AF_INET, IPPROTO_TCP, ACTIVE_TCP_STATES, &errTcp4);
    int errUdp4 = 0;
    const bool okUdp4 = queryProto(AF_INET, IPPROTO_UDP, ALL_UDP_STATES, &errUdp4);
    int errTcp6 = 0;
    const bool okTcp6 = queryProto(AF_INET6, IPPROTO_TCP, ACTIVE_TCP_STATES, &errTcp6);
    int errUdp6 = 0;
    const bool okUdp6 = queryProto(AF_INET6, IPPROTO_UDP, ALL_UDP_STATES, &errUdp6);

    ::close(nlFd);
    return okTcp4
        && okUdp4
        && (okTcp6 || isIpv6UnsupportedError(errTcp6))
        && (okUdp6 || isIpv6UnsupportedError(errUdp6));
}

void NetHelper::ScanProcSocketInodes(QHash<quint64, pid_t> &inodeToPid,
                                     const QSet<quint64> *filterInodes,
                                     bool isSuperuser,
                                     uid_t effectiveUid,
                                     QSet<pid_t> *permissionDeniedPids)
{
    Q_UNUSED(isSuperuser);
    Q_UNUSED(effectiveUid);

    inodeToPid.clear();
    if (permissionDeniedPids)
        permissionDeniedPids->clear();

    DIR *procDir = ::opendir("/proc");
    if (!procDir)
        return;

    QVector<pid_t> pids;
    pids.reserve(512);
    while (const struct dirent *ent = ::readdir(procDir))
    {
        pid_t pid = 0;
        if (parsePidName(ent->d_name, pid))
            pids.append(pid);
    }
    ::closedir(procDir);

    // Deterministic ascending PID order assigns shared socket fds to the lowest owning PID.
    std::sort(pids.begin(), pids.end());

    const bool skipFdScan = (filterInodes != nullptr && filterInodes->isEmpty());
    char fdDirPath[64];
    char linkBuf[64];

    for (const pid_t pid : std::as_const(pids))
    {
        std::snprintf(fdDirPath, sizeof(fdDirPath), "/proc/%d/fd", static_cast<int>(pid));
        DIR *fdDir = ::opendir(fdDirPath);
        if (!fdDir)
        {
            if (permissionDeniedPids && (errno == EACCES || errno == EPERM))
                permissionDeniedPids->insert(pid);
            continue;
        }

        if (!skipFdScan)
        {
            const int dfd = ::dirfd(fdDir);
            while (const struct dirent *fdEnt = ::readdir(fdDir))
            {
                if (fdEnt->d_name[0] < '0' || fdEnt->d_name[0] > '9')
                    continue;

                const ssize_t len = ::readlinkat(dfd, fdEnt->d_name, linkBuf, sizeof(linkBuf) - 1);
                if (len <= 0)
                    continue;

                quint64 inode = 0;
                if (!parseSocketInodeLink(linkBuf, len, inode))
                    continue;

                if (filterInodes && !filterInodes->contains(inode))
                    continue;

                if (!inodeToPid.contains(inode))
                    inodeToPid.insert(inode, pid);
            }
        }

        ::closedir(fdDir);
    }
}

bool NetHelper::ParseL3Packet(uint16_t ethProtoHostOrder,
                              uint8_t pktType,
                              const uint8_t *data,
                              size_t capLen,
                              uint32_t wireLen,
                              ParsedPacket &out)
{
    if (!data || wireLen == 0)
        return false;

    const bool isOutgoing = (pktType == PACKET_OUTGOING);
    if (!isOutgoing
        && pktType != PACKET_HOST
        && pktType != PACKET_BROADCAST
        && pktType != PACKET_MULTICAST)
    {
        return false;
    }

    if (ethProtoHostOrder == ETH_P_IP)
    {
        if (capLen < 20)
            return false;

        const uint8_t version = (data[0] >> 4) & 0x0F;
        if (version != 4)
            return false;

        const size_t ihl = static_cast<size_t>(data[0] & 0x0F) * 4U;
        if (ihl < 20 || capLen < ihl + 4U)
            return false;

        // Non-initial fragments do not carry L4 ports.
        if ((data[6] & 0x1F) != 0 || data[7] != 0)
            return false;

        const uint8_t proto = data[9];
        if (proto != IPPROTO_TCP && proto != IPPROTO_UDP)
            return false;

        quint32 srcBe = 0;
        quint32 dstBe = 0;
        std::memcpy(&srcBe, data + 12, 4);
        std::memcpy(&dstBe, data + 16, 4);
        if (IsLoopbackV4(srcBe) || IsLoopbackV4(dstBe))
            return false;

        const uint16_t srcPort = static_cast<uint16_t>((static_cast<uint16_t>(data[ihl]) << 8) | data[ihl + 1]);
        const uint16_t dstPort = static_cast<uint16_t>((static_cast<uint16_t>(data[ihl + 2]) << 8) | data[ihl + 3]);

        out = ParsedPacket{};
        out.Family = AF_INET;
        out.Protocol = proto;
        out.IsOutgoing = isOutgoing;
        out.WireBytes = wireLen;

        if (isOutgoing)
        {
            std::memcpy(out.LocalIp.data(), data + 12, 4);
            std::memcpy(out.RemoteIp.data(), data + 16, 4);
            out.LocalPort = srcPort;
            out.RemotePort = dstPort;
        }
        else
        {
            std::memcpy(out.LocalIp.data(), data + 16, 4);
            std::memcpy(out.RemoteIp.data(), data + 12, 4);
            out.LocalPort = dstPort;
            out.RemotePort = srcPort;
        }
        return true;
    }

    if (ethProtoHostOrder == ETH_P_IPV6)
    {
        if (capLen < 40)
            return false;

        const uint8_t version = (data[0] >> 4) & 0x0F;
        if (version != 6)
            return false;

        const uint8_t *srcPtr = data + 8;
        const uint8_t *dstPtr = data + 24;
        if (IsLoopbackV6(srcPtr) || IsLoopbackV6(dstPtr))
            return false;

        uint8_t nextHdr = data[6];
        size_t offset = 40;

        for (int extCount = 0; extCount < 6; ++extCount)
        {
            if (nextHdr == IPPROTO_TCP || nextHdr == IPPROTO_UDP)
                break;

            if (nextHdr == 0 || nextHdr == 43 || nextHdr == 60)
            {
                if (offset + 2 > capLen)
                    return false;
                const uint8_t hdrNext = data[offset];
                const size_t hdrLen = (static_cast<size_t>(data[offset + 1]) + 1U) * 8U;
                if (offset + hdrLen > capLen)
                    return false;
                nextHdr = hdrNext;
                offset += hdrLen;
            }
            else if (nextHdr == 44)
            {
                if (offset + 8 > capLen)
                    return false;
                const uint16_t fragField = static_cast<uint16_t>((static_cast<uint16_t>(data[offset + 2]) << 8) | data[offset + 3]);
                if ((fragField & 0xFFF8U) != 0)
                    return false;
                nextHdr = data[offset];
                offset += 8;
            }
            else
            {
                return false;
            }
        }

        if (nextHdr != IPPROTO_TCP && nextHdr != IPPROTO_UDP)
            return false;

        if (offset + 4 > capLen)
            return false;

        const uint16_t srcPort = static_cast<uint16_t>((static_cast<uint16_t>(data[offset]) << 8) | data[offset + 1]);
        const uint16_t dstPort = static_cast<uint16_t>((static_cast<uint16_t>(data[offset + 2]) << 8) | data[offset + 3]);

        out = ParsedPacket{};
        out.Family = AF_INET6;
        out.Protocol = nextHdr;
        out.IsOutgoing = isOutgoing;
        out.WireBytes = wireLen;

        if (isOutgoing)
        {
            std::memcpy(out.LocalIp.data(), srcPtr, 16);
            std::memcpy(out.RemoteIp.data(), dstPtr, 16);
            out.LocalPort = srcPort;
            out.RemotePort = dstPort;
        }
        else
        {
            std::memcpy(out.LocalIp.data(), dstPtr, 16);
            std::memcpy(out.RemoteIp.data(), srcPtr, 16);
            out.LocalPort = dstPort;
            out.RemotePort = srcPort;
        }
        return true;
    }

    return false;
}

quint64 NetHelper::LookupSocketInode(const SocketEndpointTable &table, const ParsedPacket &pkt)
{
    return table.LookupInode(pkt);
}

qint64 NetHelper::MonotonicMs()
{
    struct timespec ts {};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return static_cast<qint64>(ts.tv_sec) * 1000LL + static_cast<qint64>(ts.tv_nsec) / 1000000LL;
}

NetHelperCollector::~NetHelperCollector()
{
    this->Close();
}

bool NetHelperCollector::Open(int *outErrno, QString *outError)
{
    this->Close();

    this->m_loIfIndex = ::if_nametoindex("lo");

    int fd = ::socket(AF_PACKET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, htons(ETH_P_ALL));
    if (fd < 0)
    {
        const int err = errno;
        if (outErrno)
            *outErrno = err;
        if (outError)
            *outError = QString::fromLocal8Bit(std::strerror(err));
        return false;
    }

    struct sockaddr_ll sll {};
    sll.sll_family = AF_PACKET;
    sll.sll_protocol = htons(ETH_P_ALL);
    sll.sll_ifindex = 0;

    if (::bind(fd, reinterpret_cast<const struct sockaddr *>(&sll), sizeof(sll)) < 0)
    {
        const int err = errno;
        ::close(fd);
        if (outErrno)
            *outErrno = err;
        if (outError)
            *outError = QString::fromLocal8Bit(std::strerror(err));
        return false;
    }

    bool ringOk = false;
    int ver = TPACKET_V2;
    if (::setsockopt(fd, SOL_PACKET, PACKET_VERSION, &ver, sizeof(ver)) == 0)
    {
        struct tpacket_req req {};
        req.tp_block_size = TPACKET_BLOCK_SIZE;
        req.tp_block_nr = TPACKET_BLOCK_NR;
        req.tp_frame_size = TPACKET_FRAME_SIZE;
        req.tp_frame_nr = TPACKET_FRAME_NR;

        if (::setsockopt(fd, SOL_PACKET, PACKET_RX_RING, &req, sizeof(req)) == 0)
        {
            const size_t ringSize = static_cast<size_t>(TPACKET_BLOCK_SIZE) * static_cast<size_t>(TPACKET_BLOCK_NR);
            void *mapped = ::mmap(nullptr, ringSize, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (mapped != MAP_FAILED)
            {
                this->m_ring = static_cast<uint8_t *>(mapped);
                this->m_ringSize = ringSize;
                this->m_ringIdx = 0;
                ringOk = true;
            }
            else
            {
                // Recreate socket without PACKET_RX_RING so recvfrom fallback works cleanly.
                ::close(fd);
                fd = ::socket(AF_PACKET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, htons(ETH_P_ALL));
                if (fd < 0 || ::bind(fd, reinterpret_cast<const struct sockaddr *>(&sll), sizeof(sll)) < 0)
                {
                    const int err = errno;
                    if (fd >= 0)
                        ::close(fd);
                    if (outErrno)
                        *outErrno = err;
                    if (outError)
                        *outError = QString::fromLocal8Bit(std::strerror(err));
                    return false;
                }
            }
        }
    }

    this->m_fd = fd;
    this->m_usingRing = ringOk;

    const qint64 nowMs = NetHelper::MonotonicMs();
    this->refreshTables(nowMs);
    this->m_lastMissRefreshMs = nowMs;
    return true;
}

void NetHelperCollector::Close()
{
    if (this->m_ring != nullptr && this->m_ring != MAP_FAILED)
        ::munmap(this->m_ring, this->m_ringSize);
    this->m_ring = nullptr;
    this->m_ringSize = 0;
    this->m_ringIdx = 0;
    this->m_usingRing = false;

    if (this->m_fd >= 0)
        ::close(this->m_fd);
    this->m_fd = -1;
}

void NetHelperCollector::ProcessPackets()
{
    if (this->m_fd < 0)
        return;

    const qint64 nowMs = NetHelper::MonotonicMs();
    if (this->m_lastEndpointRefreshMs == 0 || (nowMs - this->m_lastEndpointRefreshMs) >= ENDPOINT_REFRESH_MS)
        this->refreshTables(nowMs);

    if (this->m_usingRing && this->m_ring)
        this->processRingPackets(nowMs);
    else
        this->processRecvPackets(nowMs);
}

void NetHelperCollector::DrainAccumulated(QHash<pid_t, NetByteCounters> &outDeltas)
{
    outDeltas = std::move(this->m_accumulated);
    this->m_accumulated.clear();
}

void NetHelperCollector::ClearAccumulated()
{
    this->m_accumulated.clear();
}

void NetHelperCollector::refreshTables(qint64 nowMs)
{
    this->m_lastEndpointRefreshMs = nowMs;

    NetHelper::QuerySocketEndpoints(this->m_endpoints);

    QSet<quint64> neededInodes;
    this->m_endpoints.CollectInodes(neededInodes);

    QHash<quint64, pid_t> inodeToPid;
    NetHelper::ScanProcSocketInodes(inodeToPid, &neededInodes, true, 0, nullptr);

    for (auto it = inodeToPid.cbegin(); it != inodeToPid.cend(); ++it)
        this->m_inodeCache.insert(it.key(), { it.value(), nowMs });

    for (auto it = this->m_inodeCache.begin(); it != this->m_inodeCache.end(); )
    {
        if ((nowMs - it.value().LastSeenMs) > INODE_TTL_MS)
            it = this->m_inodeCache.erase(it);
        else
            ++it;
    }
}

void NetHelperCollector::processRingPackets(qint64 nowMs)
{
    for (unsigned int processed = 0; processed < TPACKET_FRAME_NR; ++processed)
    {
        const unsigned int blockIdx = this->m_ringIdx / TPACKET_FRAMES_PER_BLOCK;
        const unsigned int frameInBlock = this->m_ringIdx % TPACKET_FRAMES_PER_BLOCK;
        const size_t offset = static_cast<size_t>(blockIdx) * TPACKET_BLOCK_SIZE
                            + static_cast<size_t>(frameInBlock) * TPACKET_FRAME_SIZE;

        uint8_t *framePtr = this->m_ring + offset;
        auto *hdr = reinterpret_cast<struct tpacket2_hdr *>(framePtr);

        if ((hdr->tp_status & TP_STATUS_USER) == 0)
            break;

        std::atomic_thread_fence(std::memory_order_acquire);

        const auto *sll = reinterpret_cast<const struct sockaddr_ll *>(framePtr + TPACKET_ALIGN(sizeof(struct tpacket2_hdr)));
        const bool isLoopbackIf = (this->m_loIfIndex != 0 && static_cast<unsigned int>(sll->sll_ifindex) == this->m_loIfIndex)
                                  || (sll->sll_hatype == ARPHRD_LOOPBACK);

        if (!isLoopbackIf && hdr->tp_net >= TPACKET2_HDRLEN && hdr->tp_net < TPACKET_FRAME_SIZE)
        {
            const size_t macOff = hdr->tp_mac;
            const size_t netOff = hdr->tp_net;
            const size_t delta = (netOff >= macOff) ? (netOff - macOff) : 0U;
            const size_t maxBytes = TPACKET_FRAME_SIZE - netOff;
            size_t capLen = (hdr->tp_snaplen > delta)
                                ? qMin(static_cast<size_t>(hdr->tp_snaplen - delta), maxBytes)
                                : 0U;

            const uint8_t *pktData = framePtr + netOff;
            uint16_t ethProto = ntohs(sll->sll_protocol);
            if ((ethProto == ETH_P_8021Q || ethProto == ETH_P_8021AD) && capLen >= 4U)
            {
                ethProto = static_cast<uint16_t>((static_cast<uint16_t>(pktData[2]) << 8) | pktData[3]);
                pktData += 4;
                capLen -= 4;
            }

            NetHelper::ParsedPacket parsed;
            if (NetHelper::ParseL3Packet(ethProto, sll->sll_pkttype, pktData, capLen, hdr->tp_len, parsed))
                this->attributePacket(parsed, nowMs);
        }

        std::atomic_thread_fence(std::memory_order_release);
        hdr->tp_status = TP_STATUS_KERNEL;
        this->m_ringIdx = (this->m_ringIdx + 1U) % TPACKET_FRAME_NR;
    }
}

void NetHelperCollector::processRecvPackets(qint64 nowMs)
{
    uint8_t buf[128];
    for (int iter = 0; iter < 4096; ++iter)
    {
        struct sockaddr_ll sll {};
        socklen_t sllLen = sizeof(sll);
        const ssize_t recvLen = ::recvfrom(this->m_fd,
                                           buf,
                                           sizeof(buf),
                                           MSG_TRUNC,
                                           reinterpret_cast<struct sockaddr *>(&sll),
                                           &sllLen);
        if (recvLen < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (recvLen == 0 || sllLen < sizeof(struct sockaddr_ll))
            continue;

        const bool isLoopbackIf = (this->m_loIfIndex != 0 && static_cast<unsigned int>(sll.sll_ifindex) == this->m_loIfIndex)
                                  || (sll.sll_hatype == ARPHRD_LOOPBACK);
        if (isLoopbackIf)
            continue;

        size_t capLen = qMin(static_cast<size_t>(recvLen), sizeof(buf));
        const uint8_t *pktData = buf;
        uint16_t ethProto = ntohs(sll.sll_protocol);
        if ((ethProto == ETH_P_8021Q || ethProto == ETH_P_8021AD) && capLen >= 4U)
        {
            ethProto = static_cast<uint16_t>((static_cast<uint16_t>(pktData[2]) << 8) | pktData[3]);
            pktData += 4;
            capLen -= 4;
        }

        NetHelper::ParsedPacket parsed;
        if (NetHelper::ParseL3Packet(ethProto,
                                     sll.sll_pkttype,
                                     pktData,
                                     capLen,
                                     static_cast<uint32_t>(recvLen),
                                     parsed))
        {
            this->attributePacket(parsed, nowMs);
        }
    }
}

void NetHelperCollector::attributePacket(const NetHelper::ParsedPacket &pkt, qint64 nowMs)
{
    quint64 inode = this->m_endpoints.LookupInode(pkt);
    if (inode == 0 || !this->m_inodeCache.contains(inode))
    {
        if ((nowMs - this->m_lastMissRefreshMs) >= MISS_REFRESH_MIN_MS)
        {
            this->m_lastMissRefreshMs = nowMs;
            this->refreshTables(nowMs);
            inode = this->m_endpoints.LookupInode(pkt);
        }
    }

    if (inode == 0)
        return;

    const auto it = this->m_inodeCache.constFind(inode);
    if (it == this->m_inodeCache.cend() || it.value().Pid <= 0)
        return;

    NetByteCounters &counters = this->m_accumulated[it.value().Pid];
    if (pkt.IsOutgoing)
        counters.TxBytes += pkt.WireBytes;
    else
        counters.RxBytes += pkt.WireBytes;
}

int OS::RunNetworkHelperMain()
{
    g_netHelperStopRequested = 0;

    struct sigaction sa {};
    sa.sa_handler = netHelperSignalHandler;
    ::sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    ::sigaction(SIGTERM, &sa, nullptr);
    ::sigaction(SIGINT, &sa, nullptr);
    std::signal(SIGPIPE, SIG_IGN);

    NetHelperCollector collector;
    int errNo = 0;
    QString errStr;
    if (!collector.Open(&errNo, &errStr))
    {
        writeHelperError(errNo, errStr);
        return 1;
    }

    std::printf("READY\n");
    std::fflush(stdout);

    bool paused = false;
    bool quit = false;
    QByteArray stdinBuf;
    qint64 lastEmitMs = NetHelper::MonotonicMs();

    while (!quit && !g_netHelperStopRequested)
    {
        struct pollfd fds[2] {};
        fds[0].fd = STDIN_FILENO;
        fds[0].events = POLLIN;
        nfds_t nfds = 1;

        int timeoutMs = -1;
        if (!paused)
        {
            fds[1].fd = collector.SocketFd();
            fds[1].events = POLLIN;
            nfds = 2;

            const qint64 nowMs = NetHelper::MonotonicMs();
            const qint64 elapsed = nowMs - lastEmitMs;
            timeoutMs = (elapsed >= HELPER_EMIT_MS) ? 0 : static_cast<int>(HELPER_EMIT_MS - elapsed);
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
            char cmdBuf[512];
            ssize_t n = -1;
            do
            {
                n = ::read(STDIN_FILENO, cmdBuf, sizeof(cmdBuf));
            } while (n < 0 && errno == EINTR);

            if (n <= 0)
            {
                quit = true;
            }
            else
            {
                stdinBuf.append(cmdBuf, static_cast<qsizetype>(n));
                int nlPos = -1;
                while ((nlPos = stdinBuf.indexOf('\n')) >= 0)
                {
                    const QByteArray line = stdinBuf.left(nlPos).trimmed();
                    stdinBuf.remove(0, nlPos + 1);

                    if (line == "QUIT")
                    {
                        quit = true;
                        break;
                    }
                    else if (line == "PAUSE")
                    {
                        if (!paused)
                        {
                            collector.Close();
                            collector.ClearAccumulated();
                            paused = true;
                        }
                    }
                    else if (line == "RESUME")
                    {
                        if (paused)
                        {
                            int reopenErr = 0;
                            QString reopenErrStr;
                            if (!collector.Open(&reopenErr, &reopenErrStr))
                            {
                                writeHelperError(reopenErr, reopenErrStr);
                                return 1;
                            }
                            collector.ClearAccumulated();
                            lastEmitMs = NetHelper::MonotonicMs();
                            paused = false;
                        }
                    }
                }
            }
        }
        else if (fds[0].revents & (POLLHUP | POLLERR | POLLNVAL))
        {
            quit = true;
        }

        if (quit || g_netHelperStopRequested)
            break;

        if (!paused && nfds == 2 && (fds[1].revents & POLLIN))
            collector.ProcessPackets();

        if (!paused)
        {
            const qint64 nowMs = NetHelper::MonotonicMs();
            const qint64 elapsed = nowMs - lastEmitMs;
            if (elapsed >= HELPER_EMIT_MS)
            {
                flushHelperFrame(collector, elapsed);
                lastEmitMs = nowMs;
            }
        }
    }

    collector.Close();
    return 0;
}
