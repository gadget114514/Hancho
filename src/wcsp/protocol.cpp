#include "protocol.h"

#include <algorithm>
#include <cstring>
#include <limits>

namespace wcs {
namespace {

bool Fail(std::string* error, const char* msg) {
    if (error) *error = msg;
    return false;
}

void AppendStringBytes(std::vector<uint8_t>& out, const std::string& s) {
    AppendBytes(out, s.data(), s.size());
}

std::string TlvString(const Tlv* tlv) {
    if (!tlv) return {};
    return std::string(reinterpret_cast<const char*>(tlv->value.data()),
                       tlv->value.size());
}

bool TlvU16(const Tlv* tlv, uint16_t& value) {
    if (!tlv || tlv->value.size() != 2) return false;
    value = static_cast<uint16_t>(tlv->value[0]) |
            static_cast<uint16_t>(tlv->value[1] << 8);
    return true;
}

bool TlvU32(const Tlv* tlv, uint32_t& value) {
    if (!tlv || tlv->value.size() != 4) return false;
    value = static_cast<uint32_t>(tlv->value[0]) |
            (static_cast<uint32_t>(tlv->value[1]) << 8) |
            (static_cast<uint32_t>(tlv->value[2]) << 16) |
            (static_cast<uint32_t>(tlv->value[3]) << 24);
    return true;
}

bool ParseTlvVersion(const Tlv* tlv, uint16_t& major, uint16_t& minor) {
    if (!tlv || tlv->value.size() != 4) return false;
    major = static_cast<uint16_t>(tlv->value[0]) |
            static_cast<uint16_t>(tlv->value[1] << 8);
    minor = static_cast<uint16_t>(tlv->value[2]) |
            static_cast<uint16_t>(tlv->value[3] << 8);
    return true;
}

bool ParseTlvSize(const Tlv* tlv, uint16_t& cols, uint16_t& rows) {
    if (!tlv || tlv->value.size() != 4) return false;
    cols = static_cast<uint16_t>(tlv->value[0]) |
           static_cast<uint16_t>(tlv->value[1] << 8);
    rows = static_cast<uint16_t>(tlv->value[2]) |
           static_cast<uint16_t>(tlv->value[3] << 8);
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// primitives
// ---------------------------------------------------------------------------

void AppendU8(std::vector<uint8_t>& out, uint8_t v) { out.push_back(v); }

void AppendU16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void AppendU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
}

void AppendU64(std::vector<uint8_t>& out, uint64_t v) {
    AppendU32(out, static_cast<uint32_t>(v & 0xFFFFFFFFu));
    AppendU32(out, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFu));
}

void AppendBytes(std::vector<uint8_t>& out, const void* data, size_t len) {
    if (!data || len == 0) return;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    out.insert(out.end(), p, p + len);
}

bool ReadU8(const uint8_t* data, size_t len, size_t& off, uint8_t& v) {
    if (off + 1 > len) return false;
    v = data[off++];
    return true;
}

bool ReadU16(const uint8_t* data, size_t len, size_t& off, uint16_t& v) {
    if (off + 2 > len) return false;
    v = static_cast<uint16_t>(data[off]) |
        static_cast<uint16_t>(data[off + 1] << 8);
    off += 2;
    return true;
}

bool ReadU32(const uint8_t* data, size_t len, size_t& off, uint32_t& v) {
    if (off + 4 > len) return false;
    v = static_cast<uint32_t>(data[off]) |
        (static_cast<uint32_t>(data[off + 1]) << 8) |
        (static_cast<uint32_t>(data[off + 2]) << 16) |
        (static_cast<uint32_t>(data[off + 3]) << 24);
    off += 4;
    return true;
}

bool ReadU64(const uint8_t* data, size_t len, size_t& off, uint64_t& v) {
    uint32_t lo = 0, hi = 0;
    if (!ReadU32(data, len, off, lo) || !ReadU32(data, len, off, hi)) return false;
    v = (static_cast<uint64_t>(hi) << 32) | lo;
    return true;
}

// ---------------------------------------------------------------------------
// frame codec
// ---------------------------------------------------------------------------

std::vector<uint8_t> EncodeFrame(const Frame& frame) {
    std::vector<uint8_t> out;
    out.reserve(8 + frame.payload.size());
    AppendU32(out, static_cast<uint32_t>(frame.payload.size()));
    AppendU8(out, static_cast<uint8_t>(frame.type));
    AppendU8(out, frame.flags);
    AppendU16(out, frame.stream_id);
    AppendBytes(out, frame.payload.data(), frame.payload.size());
    return out;
}

bool DecodeHeader(const uint8_t* data, size_t len, uint32_t& payload_len,
                  FrameType& type, uint8_t& flags, uint16_t& stream_id) {
    if (len < 8) return false;
    size_t off = 0;
    uint8_t type8 = 0;
    if (!ReadU32(data, len, off, payload_len) ||
        !ReadU8(data, len, off, type8) ||
        !ReadU8(data, len, off, flags) ||
        !ReadU16(data, len, off, stream_id)) {
        return false;
    }
    type = static_cast<FrameType>(type8);
    return true;
}

// ---------------------------------------------------------------------------
// TLV
// ---------------------------------------------------------------------------

void AppendTlv(std::vector<uint8_t>& out, uint16_t type,
               const void* data, size_t len) {
    AppendU16(out, type);
    AppendU32(out, static_cast<uint32_t>(len));
    AppendBytes(out, data, len);
}

void AppendTlvString(std::vector<uint8_t>& out, uint16_t type,
                     const std::string& value) {
    AppendTlv(out, type, value.data(), value.size());
}

void AppendTlvU16(std::vector<uint8_t>& out, uint16_t type, uint16_t value) {
    std::vector<uint8_t> tmp;
    AppendU16(tmp, value);
    AppendTlv(out, type, tmp.data(), tmp.size());
}

void AppendTlvU32(std::vector<uint8_t>& out, uint16_t type, uint32_t value) {
    std::vector<uint8_t> tmp;
    AppendU32(tmp, value);
    AppendTlv(out, type, tmp.data(), tmp.size());
}

bool DecodeTlvs(const uint8_t* data, size_t len, std::vector<Tlv>& out,
                std::string* error) {
    out.clear();
    size_t off = 0;
    while (off < len) {
        uint16_t type = 0;
        uint32_t length = 0;
        if (!ReadU16(data, len, off, type) ||
            !ReadU32(data, len, off, length)) {
            return Fail(error, "truncated TLV header");
        }
        if (length > len - off) {
            return Fail(error, "truncated TLV value");
        }
        Tlv tlv;
        tlv.type = type;
        tlv.value.assign(data + off, data + off + length);
        off += length;
        out.push_back(std::move(tlv));
    }
    return true;
}

const Tlv* FindTlv(const std::vector<Tlv>& tlvs, uint16_t type) {
    for (const Tlv& tlv : tlvs) {
        if (tlv.type == type) return &tlv;
    }
    return nullptr;
}

// ---------------------------------------------------------------------------
// HELLO / HELLO_ACK
// ---------------------------------------------------------------------------

std::vector<uint8_t> EncodeHello(const Hello& hello) {
    std::vector<uint8_t> out;

    AppendTlv(out, TlvMagic, kMagic, sizeof(kMagic));

    std::vector<uint8_t> version;
    AppendU16(version, hello.major);
    AppendU16(version, hello.minor);
    AppendTlv(out, TlvVersion, version.data(), version.size());

    AppendTlvString(out, TlvName, hello.name);
    AppendTlvU32(out, TlvFeatures, hello.features);

    std::vector<uint8_t> size;
    AppendU16(size, hello.cols);
    AppendU16(size, hello.rows);
    AppendTlv(out, TlvSize, size.data(), size.size());

    if (!hello.shell.empty()) AppendTlvString(out, TlvShell, hello.shell);
    if (!hello.token.empty()) AppendTlvString(out, TlvToken, hello.token);
    if (!hello.client_id.empty()) AppendTlvString(out, TlvClientId, hello.client_id);
    for (const std::string& env : hello.env) {
        AppendTlvString(out, TlvEnv, env);
    }
    return out;
}

bool DecodeHello(const uint8_t* data, size_t len, Hello& out,
                 std::string* error) {
    std::vector<Tlv> tlvs;
    if (!DecodeTlvs(data, len, tlvs, error)) return false;

    const Tlv* magic = FindTlv(tlvs, TlvMagic);
    if (!magic || magic->value.size() != 4 ||
        std::memcmp(magic->value.data(), kMagic, 4) != 0) {
        return Fail(error, "bad magic");
    }

    if (!ParseTlvVersion(FindTlv(tlvs, TlvVersion), out.major, out.minor)) {
        return Fail(error, "missing version");
    }
    if (!ParseTlvSize(FindTlv(tlvs, TlvSize), out.cols, out.rows)) {
        return Fail(error, "missing size");
    }

    const Tlv* features = FindTlv(tlvs, TlvFeatures);
    if (features) {
        uint32_t value = 0;
        if (!TlvU32(features, value)) return Fail(error, "bad features");
        out.features = value;
    } else {
        out.features = 0;
    }

    out.name = TlvString(FindTlv(tlvs, TlvName));
    out.shell = TlvString(FindTlv(tlvs, TlvShell));
    out.token = TlvString(FindTlv(tlvs, TlvToken));
    out.client_id = TlvString(FindTlv(tlvs, TlvClientId));

    out.env.clear();
    for (const Tlv& tlv : tlvs) {
        if (tlv.type == TlvEnv) out.env.push_back(TlvString(&tlv));
    }
    return true;
}

std::vector<uint8_t> EncodeHelloAck(const HelloAck& ack) {
    std::vector<uint8_t> out;

    std::vector<uint8_t> version;
    AppendU16(version, ack.major);
    AppendU16(version, ack.minor);
    AppendTlv(out, TlvVersion, version.data(), version.size());

    AppendTlvString(out, TlvName, ack.name);
    AppendTlvU32(out, TlvFeatures, ack.features);

    std::vector<uint8_t> size;
    AppendU16(size, ack.cols);
    AppendU16(size, ack.rows);
    AppendTlv(out, TlvSize, size.data(), size.size());

    AppendTlvU32(out, TlvSessionId, ack.session_id);
    if (ack.job_id > 0) AppendTlvU32(out, TlvJobId, ack.job_id);
    if (!ack.shell.empty()) AppendTlvString(out, TlvShell, ack.shell);
    AppendTlvString(out, TlvEncoding, "UTF-8");
    return out;
}

bool DecodeHelloAck(const uint8_t* data, size_t len, HelloAck& out,
                    std::string* error) {
    std::vector<Tlv> tlvs;
    if (!DecodeTlvs(data, len, tlvs, error)) return false;

    if (!ParseTlvVersion(FindTlv(tlvs, TlvVersion), out.major, out.minor)) {
        return Fail(error, "missing version");
    }
    if (!ParseTlvSize(FindTlv(tlvs, TlvSize), out.cols, out.rows)) {
        return Fail(error, "missing size");
    }

    const Tlv* features = FindTlv(tlvs, TlvFeatures);
    if (features) {
        uint32_t value = 0;
        if (!TlvU32(features, value)) return Fail(error, "bad features");
        out.features = value;
    }
    const Tlv* session = FindTlv(tlvs, TlvSessionId);
    if (session) {
        uint32_t value = 0;
        if (!TlvU32(session, value)) return Fail(error, "bad session id");
        out.session_id = value;
    }
    const Tlv* job = FindTlv(tlvs, TlvJobId);
    if (job) {
        uint32_t value = 0;
        if (!TlvU32(job, value)) return Fail(error, "bad job id");
        out.job_id = value;
    }
    out.name = TlvString(FindTlv(tlvs, TlvName));
    out.shell = TlvString(FindTlv(tlvs, TlvShell));
    return true;
}

// ---------------------------------------------------------------------------
// small messages
// ---------------------------------------------------------------------------

std::vector<uint8_t> EncodeResize(const ResizeInfo& info) {
    std::vector<uint8_t> out;
    AppendU16(out, info.cols);
    AppendU16(out, info.rows);
    return out;
}

bool DecodeResize(const uint8_t* data, size_t len, ResizeInfo& out) {
    size_t off = 0;
    return ReadU16(data, len, off, out.cols) &&
           ReadU16(data, len, off, out.rows);
}

std::vector<uint8_t> EncodeResized(const ResizedInfo& info) {
    std::vector<uint8_t> out;
    AppendU16(out, info.cols);
    AppendU16(out, info.rows);
    AppendU16(out, static_cast<uint16_t>(info.reason));
    return out;
}

bool DecodeResized(const uint8_t* data, size_t len, ResizedInfo& out) {
    size_t off = 0;
    uint16_t reason = 0;
    if (!ReadU16(data, len, off, out.cols) ||
        !ReadU16(data, len, off, out.rows) ||
        !ReadU16(data, len, off, reason)) {
        return false;
    }
    out.reason = static_cast<ResizeReason>(reason);
    return true;
}

std::vector<uint8_t> EncodeExit(const ExitInfo& info) {
    std::vector<uint8_t> out;
    AppendU16(out, static_cast<uint16_t>(info.reason));
    AppendU16(out, 0);
    AppendU32(out, static_cast<uint32_t>(info.exit_code));
    return out;
}

bool DecodeExit(const uint8_t* data, size_t len, ExitInfo& out) {
    size_t off = 0;
    uint16_t reason = 0;
    uint16_t reserved = 0;
    uint32_t code = 0;
    if (!ReadU16(data, len, off, reason) ||
        !ReadU16(data, len, off, reserved) ||
        !ReadU32(data, len, off, code)) {
        return false;
    }
    out.reason = static_cast<ExitReason>(reason);
    out.exit_code = static_cast<int32_t>(code);
    return true;
}

std::vector<uint8_t> EncodeError(const ErrorInfo& info) {
    std::vector<uint8_t> out;
    AppendU16(out, static_cast<uint16_t>(info.code));
    AppendU16(out, 0);
    AppendStringBytes(out, info.message);
    return out;
}

bool DecodeError(const uint8_t* data, size_t len, ErrorInfo& out) {
    size_t off = 0;
    uint16_t code = 0;
    uint16_t reserved = 0;
    if (!ReadU16(data, len, off, code) ||
        !ReadU16(data, len, off, reserved)) {
        return false;
    }
    out.code = static_cast<ErrorCode>(code);
    out.message.assign(reinterpret_cast<const char*>(data + off), len - off);
    return true;
}

std::vector<uint8_t> EncodePing(uint64_t nonce) {
    std::vector<uint8_t> out;
    AppendU64(out, nonce);
    return out;
}

bool DecodePing(const uint8_t* data, size_t len, uint64_t& nonce) {
    size_t off = 0;
    return ReadU64(data, len, off, nonce);
}

std::vector<uint8_t> EncodeSessionList(const std::vector<SessionInfo>& sessions) {
    std::vector<uint8_t> out;
    // Keep the whole list comfortably below the 1 MiB frame limit.
    const uint32_t count = static_cast<uint32_t>(
        (std::min)(sessions.size(), static_cast<size_t>(1024)));
    AppendU32(out, count);
    for (uint32_t i = 0; i < count; ++i) {
        const SessionInfo& s = sessions[i];
        const uint16_t nameLen = static_cast<uint16_t>(
            (std::min)(s.name.size(), static_cast<size_t>(256)));
        const uint16_t commandLen = static_cast<uint16_t>(
            (std::min)(s.command.size(), static_cast<size_t>(512)));
        AppendU32(out, s.id);
        AppendU8(out, s.state);
        AppendU16(out, nameLen);
        AppendStringBytes(out, s.name.substr(0, nameLen));
        AppendU16(out, commandLen);
        AppendStringBytes(out, s.command.substr(0, commandLen));
    }
    return out;
}

bool DecodeSessionList(const uint8_t* data, size_t len,
                       std::vector<SessionInfo>& out, std::string* error) {
    size_t off = 0;
    uint32_t count = 0;
    if (!ReadU32(data, len, off, count)) return Fail(error, "truncated session count");
    if (count > 4096) return Fail(error, "too many sessions");
    out.clear();
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        SessionInfo s;
        uint16_t nameLen = 0;
        uint16_t commandLen = 0;
        if (!ReadU32(data, len, off, s.id) ||
            !ReadU8(data, len, off, s.state) ||
            !ReadU16(data, len, off, nameLen)) {
            return Fail(error, "truncated session entry");
        }
        if (off + nameLen > len) return Fail(error, "truncated session name");
        s.name.assign(reinterpret_cast<const char*>(data + off), nameLen);
        off += nameLen;
        if (!ReadU16(data, len, off, commandLen)) {
            return Fail(error, "truncated session command length");
        }
        if (off + commandLen > len) return Fail(error, "truncated session command");
        s.command.assign(reinterpret_cast<const char*>(data + off), commandLen);
        off += commandLen;
        out.push_back(std::move(s));
    }
    return true;
}

// ---------------------------------------------------------------------------
// WCSP 1.3 session control messages
// ---------------------------------------------------------------------------

namespace {

bool ReadLenString16(const uint8_t* data, size_t len, size_t& off,
                     std::string& out, const char* errMsg, std::string* error) {
    uint16_t strLen = 0;
    if (!ReadU16(data, len, off, strLen)) return Fail(error, errMsg);
    if (off + strLen > len) return Fail(error, errMsg);
    out.assign(reinterpret_cast<const char*>(data + off), strLen);
    off += strLen;
    return true;
}

void AppendLenString16(std::vector<uint8_t>& out, const std::string& s, size_t maxLen) {
    const uint16_t n = static_cast<uint16_t>((std::min)(s.size(), maxLen));
    AppendU16(out, n);
    AppendBytes(out, s.data(), n);
}

} // namespace

std::vector<uint8_t> EncodeKillSession(const KillSessionRequest& req) {
    std::vector<uint8_t> out;
    AppendU32(out, req.session_id);
    return out;
}

bool DecodeKillSession(const uint8_t* data, size_t len,
                       KillSessionRequest& out, std::string* error) {
    size_t off = 0;
    if (!ReadU32(data, len, off, out.session_id)) {
        return Fail(error, "truncated kill session id");
    }
    return true;
}

std::vector<uint8_t> EncodeKillSessionAck(const KillSessionResult& res) {
    std::vector<uint8_t> out;
    AppendU32(out, res.session_id);
    AppendU8(out, res.ok ? 1 : 0);
    AppendLenString16(out, res.message, 1024);
    return out;
}

bool DecodeKillSessionAck(const uint8_t* data, size_t len,
                          KillSessionResult& out, std::string* error) {
    size_t off = 0;
    uint8_t okByte = 0;
    if (!ReadU32(data, len, off, out.session_id) ||
        !ReadU8(data, len, off, okByte)) {
        return Fail(error, "truncated kill session ack");
    }
    out.ok = okByte != 0;
    if (!ReadLenString16(data, len, off, out.message, "truncated kill session message", error)) {
        return false;
    }
    return true;
}

std::vector<uint8_t> EncodeCreateSession(const CreateSessionRequest& req) {
    std::vector<uint8_t> out;
    AppendU16(out, req.cols);
    AppendU16(out, req.rows);
    AppendLenString16(out, req.shell, 4096);
    AppendLenString16(out, req.name, 256);
    AppendLenString16(out, req.cwd, 4096);
    const uint16_t envCount = static_cast<uint16_t>(
        (std::min)(req.env.size(), static_cast<size_t>(256)));
    AppendU16(out, envCount);
    for (uint16_t i = 0; i < envCount; ++i) {
        AppendLenString16(out, req.env[i], 4096);
    }
    return out;
}

bool DecodeCreateSession(const uint8_t* data, size_t len,
                         CreateSessionRequest& out, std::string* error) {
    size_t off = 0;
    if (!ReadU16(data, len, off, out.cols) ||
        !ReadU16(data, len, off, out.rows)) {
        return Fail(error, "truncated create session size");
    }
    if (!ReadLenString16(data, len, off, out.shell, "truncated create session shell", error) ||
        !ReadLenString16(data, len, off, out.name, "truncated create session name", error) ||
        !ReadLenString16(data, len, off, out.cwd, "truncated create session cwd", error)) {
        return false;
    }
    out.env.clear();
    if (off < len) {
        uint16_t envCount = 0;
        if (!ReadU16(data, len, off, envCount)) {
            return Fail(error, "truncated create session env count");
        }
        if (envCount > 1024) {
            return Fail(error, "too many env entries");
        }
        out.env.reserve(envCount);
        for (uint16_t i = 0; i < envCount; ++i) {
            std::string entry;
            if (!ReadLenString16(data, len, off, entry, "truncated create session env", error)) {
                return false;
            }
            out.env.push_back(std::move(entry));
        }
    }
    return true;
}

std::vector<uint8_t> EncodeCreateSessionAck(const CreateSessionResult& res) {
    std::vector<uint8_t> out;
    AppendU8(out, res.ok ? 1 : 0);
    AppendU32(out, res.session_id);
    AppendU16(out, res.cols);
    AppendU16(out, res.rows);
    AppendLenString16(out, res.name, 256);
    AppendLenString16(out, res.command, 4096);
    AppendLenString16(out, res.error, 1024);
    return out;
}

bool DecodeCreateSessionAck(const uint8_t* data, size_t len,
                            CreateSessionResult& out, std::string* error) {
    size_t off = 0;
    uint8_t okByte = 0;
    if (!ReadU8(data, len, off, okByte) ||
        !ReadU32(data, len, off, out.session_id) ||
        !ReadU16(data, len, off, out.cols) ||
        !ReadU16(data, len, off, out.rows)) {
        return Fail(error, "truncated create session ack");
    }
    out.ok = okByte != 0;
    if (!ReadLenString16(data, len, off, out.name, "truncated create session ack name", error) ||
        !ReadLenString16(data, len, off, out.command, "truncated create session ack command", error) ||
        !ReadLenString16(data, len, off, out.error, "truncated create session ack error", error)) {
        return false;
    }
    return true;
}

} // namespace wcs
