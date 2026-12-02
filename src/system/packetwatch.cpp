// SPDX-License-Identifier: GPL-2.0-or-later
#include "packetwatch.h"

#include <QByteArray>
#include <QFile>
#include <QHash>

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <linux/bpf.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

namespace
{
// layout of the only element of the array map, shared with the program below
struct Record {
    quint64 monotonicNs;
    quint64 cgroupId;
    quint32 ifindex;
    quint32 family;
    quint32 protocol;
    quint32 localPort; // host byte order
    quint32 remotePort; // network byte order in the low 16 bits
    quint32 pad;
};
struct State {
    quint32 armed;
    quint32 count; // slots claimed since arming, may exceed Slots
    quint64 offsetNs; // CLOCK_BOOTTIME - CLOCK_MONOTONIC when armed
    Record records[PacketWatch::Slots];
};
static_assert(sizeof(Record) == 40);
static_assert(offsetof(State, records) == 16);

// a packet counts as after a resume when the boot time offset grew by more than this since arming
constexpr qint32 SleptNs = 1000000;

long bpf(int cmd, bpf_attr *attr)
{
    return syscall(__NR_bpf, cmd, attr, sizeof(*attr));
}

qint64 clockNs(clockid_t clock)
{
    timespec ts{};
    clock_gettime(clock, &ts);
    return qint64(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// eBPF assembler for the few instructions the program needs
class Program
{
public:
    enum Reg : quint8 { R0, R1, R2, R3, R4, R5, R6, R7, R8, R9, R10 };

    void movReg(Reg dst, Reg src) { add(BPF_ALU64 | BPF_MOV | BPF_X, dst, src, 0, 0); }
    void movImm(Reg dst, qint32 imm) { add(BPF_ALU64 | BPF_MOV | BPF_K, dst, R0, 0, imm); }
    void aluImm(quint8 op, Reg dst, qint32 imm) { add(BPF_ALU64 | op | BPF_K, dst, R0, 0, imm); }
    void aluReg(quint8 op, Reg dst, Reg src) { add(BPF_ALU64 | op | BPF_X, dst, src, 0, 0); }
    void load(quint8 size, Reg dst, Reg src, qint16 off) { add(BPF_LDX | size | BPF_MEM, dst, src, off, 0); }
    void store(quint8 size, Reg dst, qint16 off, Reg src) { add(BPF_STX | size | BPF_MEM, dst, src, off, 0); }
    void storeImm(quint8 size, Reg dst, qint16 off, qint32 imm) { add(BPF_ST | size | BPF_MEM, dst, R0, off, imm); }
    // src = atomic fetch-and-add of src to *(dst + off)
    void fetchAdd(quint8 size, Reg dst, qint16 off, Reg src) { add(BPF_STX | size | BPF_ATOMIC, dst, src, off, BPF_ADD | BPF_FETCH); }
    void loadMapFd(Reg dst, int fd)
    {
        add(BPF_LD | BPF_DW | BPF_IMM, dst, Reg(BPF_PSEUDO_MAP_FD), 0, fd);
        add(0, R0, R0, 0, 0);
    }
    void call(qint32 helper) { add(BPF_JMP | BPF_CALL, R0, R0, 0, helper); }
    void exit() { add(BPF_JMP | BPF_EXIT, R0, R0, 0, 0); }
    void jumpImm(quint8 op, Reg dst, qint32 imm, const char *label)
    {
        m_fixups.push_back({int(m_insns.size()), label});
        add(BPF_JMP | op | BPF_K, dst, R0, 0, imm);
    }
    void label(const char *name) { m_labels.insert(QByteArray(name), int(m_insns.size())); }

    std::vector<bpf_insn> finish()
    {
        for (const auto &[index, name] : m_fixups) {
            m_insns[index].off = qint16(m_labels.value(QByteArray(name)) - index - 1);
        }
        return m_insns;
    }

private:
    void add(quint8 code, Reg dst, Reg src, qint16 off, qint32 imm)
    {
        bpf_insn insn{};
        insn.code = code;
        insn.dst_reg = dst;
        insn.src_reg = src;
        insn.off = off;
        insn.imm = imm;
        m_insns.push_back(insn);
    }

    std::vector<bpf_insn> m_insns;
    std::vector<std::pair<int, const char *>> m_fixups;
    QHash<QByteArray, int> m_labels;
};

// cgroup_skb ingress program: while armed and after a resume, claims a slot and records the packet. Always lets
// the packet pass.
std::vector<bpf_insn> buildProgram(int map)
{
    using P = Program;
    constexpr qint16 KeyOff = -4;
    constexpr qint16 CgroupOff = -16;
    constexpr qint16 ProtocolOff = -20;
    constexpr auto rec = [](size_t field) {
        return qint16(offsetof(State, records) + field);
    };
    P p;
    p.movReg(P::R6, P::R1); // r6 = ctx
    p.storeImm(BPF_W, P::R10, KeyOff, 0);
    p.loadMapFd(P::R1, map);
    p.movReg(P::R2, P::R10);
    p.aluImm(BPF_ADD, P::R2, KeyOff);
    p.call(BPF_FUNC_map_lookup_elem);
    p.jumpImm(BPF_JEQ, P::R0, 0, "out");
    p.movReg(P::R7, P::R0); // r7 = state
    p.load(BPF_W, P::R1, P::R7, offsetof(State, armed));
    p.jumpImm(BPF_JEQ, P::R1, 0, "out");
    p.call(BPF_FUNC_ktime_get_ns);
    p.movReg(P::R8, P::R0); // r8 = CLOCK_MONOTONIC
    p.call(BPF_FUNC_ktime_get_boot_ns);
    p.aluReg(BPF_SUB, P::R0, P::R8); // r0 = boot time offset
    p.load(BPF_DW, P::R1, P::R7, offsetof(State, offsetNs));
    p.aluImm(BPF_ADD, P::R1, SleptNs);
    // not slept since arming: nothing to record (a jump with a register operand is not needed elsewhere)
    p.aluReg(BPF_SUB, P::R0, P::R1);
    p.jumpImm(BPF_JSLE, P::R0, 0, "out");
    p.movReg(P::R1, P::R6);
    p.call(BPF_FUNC_skb_cgroup_id);
    p.store(BPF_DW, P::R10, CgroupOff, P::R0);
    p.storeImm(BPF_W, P::R10, ProtocolOff, 0);
    p.load(BPF_DW, P::R1, P::R6, offsetof(__sk_buff, sk));
    p.jumpImm(BPF_JEQ, P::R1, 0, "claim");
    p.call(BPF_FUNC_sk_fullsock);
    p.jumpImm(BPF_JEQ, P::R0, 0, "claim");
    p.load(BPF_W, P::R1, P::R0, offsetof(bpf_sock, protocol));
    p.store(BPF_W, P::R10, ProtocolOff, P::R1);
    p.label("claim");
    p.movImm(P::R1, 1);
    p.fetchAdd(BPF_W, P::R7, offsetof(State, count), P::R1);
    p.jumpImm(BPF_JGE, P::R1, PacketWatch::Slots, "out");
    p.aluImm(BPF_MUL, P::R1, sizeof(Record));
    p.movReg(P::R2, P::R7);
    p.aluReg(BPF_ADD, P::R2, P::R1); // r2 = state + slot * sizeof(Record)
    p.store(BPF_DW, P::R2, rec(offsetof(Record, monotonicNs)), P::R8);
    p.load(BPF_DW, P::R1, P::R10, CgroupOff);
    p.store(BPF_DW, P::R2, rec(offsetof(Record, cgroupId)), P::R1);
    p.load(BPF_W, P::R1, P::R6, offsetof(__sk_buff, ifindex));
    p.store(BPF_W, P::R2, rec(offsetof(Record, ifindex)), P::R1);
    p.load(BPF_W, P::R1, P::R6, offsetof(__sk_buff, family));
    p.store(BPF_W, P::R2, rec(offsetof(Record, family)), P::R1);
    p.load(BPF_W, P::R1, P::R10, ProtocolOff);
    p.store(BPF_W, P::R2, rec(offsetof(Record, protocol)), P::R1);
    p.load(BPF_W, P::R1, P::R6, offsetof(__sk_buff, local_port));
    p.store(BPF_W, P::R2, rec(offsetof(Record, localPort)), P::R1);
    p.load(BPF_W, P::R1, P::R6, offsetof(__sk_buff, remote_port));
    p.store(BPF_W, P::R2, rec(offsetof(Record, remotePort)), P::R1);
    p.label("out");
    p.movImm(P::R0, 1);
    p.exit();
    return p.finish();
}

QString errnoText(const char *what)
{
    return QString::fromLatin1(what) + QStringLiteral(": ") + QString::fromLocal8Bit(std::strerror(errno));
}
}

PacketWatch::~PacketWatch()
{
    for (int fd : {m_link, m_prog, m_map}) {
        if (fd >= 0) {
            close(fd);
        }
    }
}

bool PacketWatch::start(const QString &cgroupRoot)
{
    bpf_attr attr{};
    attr.map_type = BPF_MAP_TYPE_ARRAY;
    attr.key_size = sizeof(quint32);
    attr.value_size = sizeof(State);
    attr.max_entries = 1;
    std::strncpy(attr.map_name, "lull_wake", sizeof(attr.map_name) - 1);
    m_map = int(bpf(BPF_MAP_CREATE, &attr));
    if (m_map < 0) {
        m_error = errnoText("BPF map");
        return false;
    }
    if (!writeState(false)) {
        return false;
    }

    const std::vector<bpf_insn> insns = buildProgram(m_map);
    static const char license[] = "GPL";
    std::vector<char> log;
    for (int attempt = 0; attempt < 2 && m_prog < 0; ++attempt) {
        attr = {};
        attr.prog_type = BPF_PROG_TYPE_CGROUP_SKB;
        attr.expected_attach_type = BPF_CGROUP_INET_INGRESS;
        attr.insns = quint64(reinterpret_cast<quintptr>(insns.data()));
        attr.insn_cnt = quint32(insns.size());
        attr.license = quint64(reinterpret_cast<quintptr>(license));
        std::strncpy(attr.prog_name, "lull_wake", sizeof(attr.prog_name) - 1);
        if (attempt == 1) {
            // second attempt only to get the verifier's explanation
            log.assign(65536, '\0');
            attr.log_buf = quint64(reinterpret_cast<quintptr>(log.data()));
            attr.log_size = quint32(log.size());
            attr.log_level = 1;
        }
        m_prog = int(bpf(BPF_PROG_LOAD, &attr));
    }
    if (m_prog < 0) {
        m_error = errnoText("BPF program");
        if (!log.empty() && log[0]) {
            m_error += QStringLiteral("\n") + QString::fromLocal8Bit(log.data()).trimmed().right(2000);
        }
        return false;
    }

    const int cgroup = open(QFile::encodeName(cgroupRoot).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (cgroup < 0) {
        m_error = errnoText("cgroup root");
        return false;
    }
    // a link detaches the program when the service exits, however it exits
    attr = {};
    attr.link_create.prog_fd = quint32(m_prog);
    attr.link_create.target_fd = quint32(cgroup);
    attr.link_create.attach_type = BPF_CGROUP_INET_INGRESS;
    m_link = int(bpf(BPF_LINK_CREATE, &attr));
    const int linkErrno = errno;
    close(cgroup);
    if (m_link < 0) {
        errno = linkErrno;
        m_error = errnoText("BPF link to the root cgroup");
        return false;
    }
    return true;
}

bool PacketWatch::writeState(bool armed)
{
    State state{};
    state.armed = armed ? 1 : 0;
    state.offsetNs = quint64(clockNs(CLOCK_BOOTTIME) - clockNs(CLOCK_MONOTONIC));
    const quint32 key = 0;
    bpf_attr attr{};
    attr.map_fd = quint32(m_map);
    attr.key = quint64(reinterpret_cast<quintptr>(&key));
    attr.value = quint64(reinterpret_cast<quintptr>(&state));
    attr.flags = BPF_ANY;
    if (bpf(BPF_MAP_UPDATE_ELEM, &attr) < 0) {
        m_error = errnoText("BPF map update");
        return false;
    }
    return true;
}

bool PacketWatch::arm()
{
    return m_map >= 0 && writeState(true);
}

void PacketWatch::disarm()
{
    if (m_map >= 0) {
        writeState(false);
    }
}

QList<PacketWatch::Packet> PacketWatch::packets() const
{
    QList<Packet> result;
    if (m_map < 0) {
        return result;
    }
    State state{};
    const quint32 key = 0;
    bpf_attr attr{};
    attr.map_fd = quint32(m_map);
    attr.key = quint64(reinterpret_cast<quintptr>(&key));
    attr.value = quint64(reinterpret_cast<quintptr>(&state));
    if (bpf(BPF_MAP_LOOKUP_ELEM, &attr) < 0) {
        return result;
    }
    const int count = int(std::min<quint32>(state.count, Slots));
    for (int i = 0; i < count; ++i) {
        const Record &record = state.records[i];
        // a slot claimed but not written yet
        if (!record.monotonicNs) {
            continue;
        }
        Packet packet;
        packet.monotonicNs = record.monotonicNs;
        packet.cgroupId = record.cgroupId;
        packet.ifindex = record.ifindex;
        packet.family = record.family;
        packet.protocol = record.protocol;
        packet.localPort = quint16(record.localPort);
        packet.remotePort = ntohs(quint16(record.remotePort));
        result << packet;
    }
    std::sort(result.begin(), result.end(), [](const Packet &a, const Packet &b) {
        return a.monotonicNs < b.monotonicNs;
    });
    return result;
}
