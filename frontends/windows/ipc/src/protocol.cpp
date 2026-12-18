#include "mokz/ipc/protocol.hpp"

namespace mokz::ipc {

bool isKnownMsgType(std::uint16_t raw) noexcept {
    switch (static_cast<MsgType>(raw)) {
    case MsgType::Ping:
    case MsgType::Pong:
    case MsgType::CreateSession:
    case MsgType::DestroySession:
    case MsgType::TestKeyEvent:
    case MsgType::KeyEvent:
    case MsgType::SelectCandidate:
    case MsgType::CommitAction:
    case MsgType::SessionStateResp:
    case MsgType::ShutdownServer:
        return true;
    }
    return false;
}

bool isRequestMsgType(MsgType t) noexcept {
    switch (t) {
    case MsgType::Ping:
    case MsgType::CreateSession:
    case MsgType::DestroySession:
    case MsgType::TestKeyEvent:
    case MsgType::KeyEvent:
    case MsgType::SelectCandidate:
    case MsgType::CommitAction:
    case MsgType::ShutdownServer:
        return true;
    case MsgType::Pong:
    case MsgType::SessionStateResp:
        return false;
    }
    return false;
}

MsgType expectedResponseType(MsgType request) noexcept {
    return request == MsgType::Ping ? MsgType::Pong : MsgType::SessionStateResp;
}

std::string_view msgTypeName(MsgType t) noexcept {
    switch (t) {
    case MsgType::Ping:             return "PING";
    case MsgType::Pong:             return "PONG";
    case MsgType::CreateSession:    return "CREATE_SESSION";
    case MsgType::DestroySession:   return "DESTROY_SESSION";
    case MsgType::TestKeyEvent:     return "TEST_KEY_EVENT";
    case MsgType::KeyEvent:         return "KEY_EVENT";
    case MsgType::SelectCandidate:  return "SELECT_CANDIDATE";
    case MsgType::CommitAction:     return "COMMIT_ACTION";
    case MsgType::SessionStateResp: return "SESSION_STATE_RESP";
    case MsgType::ShutdownServer:   return "SHUTDOWN_SERVER";
    }
    return "UNKNOWN";
}

bool isKnownStatus(std::uint32_t raw) noexcept {
    return raw <= static_cast<std::uint32_t>(Status::PermissionDenied);
}

std::string_view statusName(Status s) noexcept {
    switch (s) {
    case Status::Ok:                   return "OK";
    case Status::MalformedRequest:     return "MALFORMED_REQUEST";
    case Status::UnknownSession:       return "UNKNOWN_SESSION";
    case Status::SessionLimitExceeded: return "SESSION_LIMIT_EXCEEDED";
    case Status::UnsupportedMessage:   return "UNSUPPORTED_MESSAGE";
    case Status::ServerShuttingDown:   return "SERVER_SHUTTING_DOWN";
    case Status::InternalError:        return "INTERNAL_ERROR";
    case Status::ResponseTooLarge:     return "RESPONSE_TOO_LARGE";
    case Status::PermissionDenied:     return "PERMISSION_DENIED";
    }
    return "UNKNOWN_STATUS";
}

std::string_view headerErrorName(HeaderError e) noexcept {
    switch (e) {
    case HeaderError::None:            return "none";
    case HeaderError::Truncated:       return "truncated";
    case HeaderError::BadMagic:        return "bad_magic";
    case HeaderError::VersionMismatch: return "version_mismatch";
    case HeaderError::UnknownFlags:    return "unknown_flags";
    case HeaderError::PayloadTooLarge: return "payload_too_large";
    }
    return "unknown";
}

namespace {

void putU16(std::uint8_t* p, std::uint16_t v) noexcept {
    p[0] = static_cast<std::uint8_t>(v & 0xFFu);
    p[1] = static_cast<std::uint8_t>((v >> 8) & 0xFFu);
}

void putU32(std::uint8_t* p, std::uint32_t v) noexcept {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu);
}

void putU64(std::uint8_t* p, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu);
}

std::uint16_t getU16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[0]) |
                                      static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8));
}

std::uint32_t getU32(const std::uint8_t* p) noexcept {
    std::uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<std::uint32_t>(p[i]) << (8 * i);
    return v;
}

std::uint64_t getU64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    return v;
}

} // namespace

void encodeFrameHeader(const FrameHeader& h, std::uint8_t out[kFrameHeaderSize]) noexcept {
    putU32(out + 0, h.magic);
    putU16(out + 4, h.version);
    putU16(out + 6, h.msgType);
    putU32(out + 8, h.flags);
    putU32(out + 12, h.payloadSize);
    putU64(out + 16, h.requestId);
}

HeaderError decodeFrameHeader(const std::uint8_t* data, std::size_t size, FrameHeader& out) noexcept {
    out = FrameHeader{};
    if (data == nullptr || size < kFrameHeaderSize) return HeaderError::Truncated;

    FrameHeader h;
    h.magic       = getU32(data + 0);
    h.version     = getU16(data + 4);
    h.msgType     = getU16(data + 6);
    h.flags       = getU32(data + 8);
    h.payloadSize = getU32(data + 12);
    h.requestId   = getU64(data + 16);

    if (h.magic != kMagic) return HeaderError::BadMagic;
    if (h.version != kProtocolVersion) return HeaderError::VersionMismatch;
    if ((h.flags & ~static_cast<std::uint32_t>(kFlagsKnownMask)) != 0) return HeaderError::UnknownFlags;
    if (h.payloadSize > kMaxPayloadSize) return HeaderError::PayloadTooLarge;

    out = h;
    return HeaderError::None;
}

} // namespace mokz::ipc
