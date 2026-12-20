#pragma once
// Pure parsing helpers for Shoutcast/Icecast in-band song titles. ReadIcyBlock is fed by the WinHTTP stream reader in
// Network.cpp and IcyTitle is used by the karaoke/lyrics code (Karaoke.cpp) to show the current radio song. No I/O or
// Win32 state here, so the functions are safe to call from any thread.
#include <string>
#include <string_view>

namespace maximus_studio::net {

// Shoutcast/Icecast in-band metadata. Asked with "Icy-MetaData: 1", the server answers with an icy-metaint header and
// inserts, after every `metaint` bytes of audio, one length byte (in 16-byte units) and a block of that many bytes:
// "StreamTitle='Artist - Title';StreamUrl='';" padded with zeros.

// NeedMore: the buffer does not yet hold the whole block, append more stream bytes and call again.
enum class IcyRead { NeedMore, Complete };
// Looks for the first metadata block in the `stream` received so far; `block` is its content, empty for a zero length.
IcyRead ReadIcyBlock(std::string_view stream, size_t metaint, std::string& block);
// The song announced by a block (UTF-8, else Windows-1252), without control characters; empty if the block names none.
std::wstring IcyTitle(std::string_view block);

} // namespace maximus_studio::net
