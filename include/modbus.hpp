#pragma once
// C++17/C++23 RAII wrapper for libmodbus 3.2.0: a Modbus client over TCP or a serial line (RTU), and a small
// TCP server for one client at a time. Errors carry the libmodbus code (modbus::errc) or the system's code.

#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX // modbus.h includes <windows.h> through winsock2.h
#endif
#if defined(_WINSOCKAPI_) && !defined(_WINSOCK2API_) && defined(SOCKET_ERROR)
// <windows.h> has already included winsock.h, and winsock2.h, which modbus.h includes, cannot follow it. (Without
// SOCKET_ERROR it has not: the program defined _WINSOCKAPI_ itself to keep winsock.h out.)
// modbus.h needs nothing from winsock2.h, and winsock.h has the few calls used here.
#define _WINSOCK2API_
#include <modbus.h>
#undef _WINSOCK2API_
#else
#include <modbus.h>
#endif
#ifndef _WIN32
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

namespace modbus {

// errc, category(), Error, Parity and Block are shared by the C++17 and C++23 variants below: one category
// object, so error codes compare equal in a program that mixes both standards.

// The codes of modbus.h above MODBUS_ENOBASE, as std::error_code: e.code == modbus::errc::illegal_data_address.
enum class errc {
    // The other side answered with a Modbus exception. The wrapper also gives illegal_data_address for an
    // address outside 0..65535, and C gives illegal_data_value for a count outside the protocol's limits;
    // then nothing was sent.
    illegal_function = EMBXILFUN,
    illegal_data_address = EMBXILADD,
    illegal_data_value = EMBXILVAL,
    server_failure = EMBXSFAIL,
    acknowledge = EMBXACK,
    server_busy = EMBXSBUSY,
    negative_acknowledge = EMBXNACK,
    memory_parity = EMBXMEMPAR,
    gateway_path = EMBXGPATH,
    gateway_target = EMBXGTAR,
    // The answer (or, in Server, the request) is broken.
    bad_crc = EMBBADCRC,
    bad_data = EMBBADDATA,
    bad_exception = EMBBADEXC,
    bad_slave = EMBBADSLAVE,
    // In modbus.h, but libmodbus 3.2.0 never gives them.
    unknown_exception = EMBUNKEXC,
    too_many_data = EMBMDATA,
};

} // namespace modbus

template <>
struct std::is_error_code_enum<modbus::errc> : std::true_type {};

namespace modbus {

// name() "modbus"; message() is modbus_strerror()'s text.
inline const std::error_category& category() noexcept
{
    struct Category : std::error_category {
        const char* name() const noexcept override { return "modbus"; }
        std::string message(int c) const override
        {
            // C has no text for these and asks strerror(), which is not thread-safe everywhere. A device can
            // cause the first two: MODBUS_ENOBASE + the exception code it sent, 0 or 9.
            if (c < EMBXILFUN || c > EMBBADSLAVE || c == MODBUS_ENOBASE + MODBUS_EXCEPTION_NOT_DEFINED || c == EMBUNKEXC)
                return "Unknown Modbus error";
            return modbus_strerror(c);
        }
    };
    static const Category c;
    return c;
}

inline std::error_code make_error_code(errc e) noexcept { return {static_cast<int>(e), category()}; }

struct Error {
    std::error_code code; // compare: e.code == modbus::errc::bad_data, e.code == std::errc::timed_out
    std::string message;  // code.message(): libmodbus gives no other text
};

enum class Parity : char { None = 'N', Even = 'E', Odd = 'O' };

// A table of a Mapping: `count` values, the first one at the Modbus address `start`.
struct Block {
    int start = 0;
    int count = 0;
};

} // namespace modbus

// C++23: std::expected and std::span. Older: the header-only tl::expected and span-lite (which
// itself uses std::span in C++20), fetched by CMake and installed next to this header.
// Each variant opens its own inline namespace, so a program mixing C++17 and C++23 targets gets
// distinct symbols instead of one inline function name with two different return types.
#if __has_include(<version>)
#include <version>
#endif
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
#include <expected>
#include <span>
namespace modbus { inline namespace cxx23 {
using std::expected;
using std::span;
using std::unexpected;
#else
#include <nonstd/span.hpp>
#include <tl/expected.hpp>
namespace modbus { inline namespace cxx17 {
using nonstd::span;
using tl::expected;
using tl::unexpected;
#endif

template <class T>
using Result = expected<T, Error>;

// The exception API for every function: throws std::system_error(code, message).
template <class T>
T orThrow(Result<T> r)
{
    if (!r) {
        const Error& e = r.error();
        if (e.message == e.code.message())
            throw std::system_error(e.code); // what() would repeat the same text twice
        throw std::system_error(e.code, e.message);
    }
    if constexpr (!std::is_void_v<T>)
        return std::move(*r);
}

namespace detail {

inline unexpected<Error> fail(std::error_code e) { return unexpected<Error>(Error{e, e.message()}); }
inline unexpected<Error> fail(std::errc e) { return fail(std::make_error_code(e)); }

// Before every C call whose error is read with lastError(): libmodbus does not always set errno.
inline void clearError() noexcept
{
    errno = 0;
#ifdef _WIN32
    WSASetLastError(0);
#endif
}

#ifdef _WIN32
// Winsock codes as the errno values other systems give, because std::system_category() of GCC does not know
// them: there WSAECONNRESET is not equal to std::errc::connection_reset. WSAEINVAL is left out on purpose:
// Client::exchange() takes EINVAL for "C refused the arguments and sent nothing".
inline std::error_code windowsError(int e) noexcept
{
    const auto is = [](std::errc c) { return std::make_error_code(c); };
    switch (e) {
    case WSAEINTR: return is(std::errc::interrupted);
    case WSAEACCES: return is(std::errc::permission_denied);
    case WSAEMFILE: return is(std::errc::too_many_files_open);
    case WSAEWOULDBLOCK: return is(std::errc::operation_would_block);
    case WSAENOTSOCK: return is(std::errc::not_a_socket);
    case WSAEAFNOSUPPORT: return is(std::errc::address_family_not_supported);
    case WSAEADDRINUSE: return is(std::errc::address_in_use);
    case WSAEADDRNOTAVAIL: return is(std::errc::address_not_available);
    case WSAENETDOWN: return is(std::errc::network_down);
    case WSAENETUNREACH: return is(std::errc::network_unreachable);
    case WSAENETRESET: return is(std::errc::network_reset);
    case WSAECONNABORTED: return is(std::errc::connection_aborted);
    case WSAECONNRESET: return is(std::errc::connection_reset);
    case WSAENOBUFS: return is(std::errc::no_buffer_space);
    case WSAENOTCONN: return is(std::errc::not_connected);
    case WSAESHUTDOWN: return is(std::errc::broken_pipe);
    case WSAETIMEDOUT: return is(std::errc::timed_out);
    case WSAECONNREFUSED: return is(std::errc::connection_refused);
    case WSAEHOSTUNREACH: return is(std::errc::host_unreachable);
    default: return {e, std::system_category()};
    }
}
#endif

// Why the C call has failed. On Windows libmodbus sets errno only for what it checks itself; what a socket or
// serial port call reports stays in GetLastError(), which is the same value as WSAGetLastError().
inline std::error_code lastError() noexcept
{
#ifdef _WIN32
    const int system = WSAGetLastError();
    if (errno == 0 && system != 0)
        return windowsError(system);
#endif
    if (errno >= MODBUS_ENOBASE)
        return {errno, category()};
    return {errno != 0 ? errno : EIO, std::generic_category()};
}

struct Free {
    void operator()(modbus_t* c) const noexcept
    {
        modbus_close(c); // modbus_free alone leaves the socket or the serial port open
        modbus_free(c);
    }
    void operator()(modbus_mapping_t* m) const noexcept { modbus_mapping_free(m); }
};
using Context = std::unique_ptr<modbus_t, Free>;

// modbus_new_tcp_pi: IPv4 and IPv6, names and addresses.
inline Result<Context> newTcp(std::string_view host, int port)
{
    // An empty host would mean "this computer" to a client on Windows and "every address" to a server.
    if (host.empty() || host.find('\0') != host.npos || port < 0 || port > 65535)
        return fail(std::errc::invalid_argument);
    const std::string node(host), service = std::to_string(port);
    clearError();
    Context c(modbus_new_tcp_pi(node.c_str(), service.c_str()));
    if (!c)
        return fail(lastError());
    return c;
}

// The upper limit, 24 days, is where libmodbus's own arithmetic on Windows would overflow.
inline Result<void> setTimeout(modbus_t* c, std::chrono::microseconds t, int (*set)(modbus_t*, std::uint32_t, std::uint32_t))
{
    if (t.count() < 0 || t > std::chrono::milliseconds(INT_MAX))
        return fail(std::errc::invalid_argument);
    const auto s = std::chrono::duration_cast<std::chrono::seconds>(t);
    clearError();
    if (set(c, static_cast<std::uint32_t>(s.count()), static_cast<std::uint32_t>((t - s).count())) == -1)
        return fail(lastError());
    return {};
}

} // namespace detail

// Client (Modbus master). Owns a modbus_t with its socket or serial port; move-only. Every call waits for the
// answer. One object must not be used from two threads at the same time.
//
// Addresses are the ones sent, from 0 ("holding register 40001" is address 0). Before connect() and after
// close() every read and write gives std::errc::not_connected, after a move from it std::errc::invalid_argument.
//
// After a failed read or write over TCP the connection is closed, unless the other side answered with a Modbus
// exception or nothing was sent: the late or remaining part of that answer could spoil the next calls. When
// isConnected() is false, call connect() again. A serial port stays open, and what came in late is thrown away
// before the next request; only a system error other than a timeout, e.g. an unplugged adapter, closes it.
// libmodbus's error recovery is never turned on: it repeats a request without end.
class Client {
public:
    // host: a name or an IPv4 or IPv6 address. unit: the device behind a gateway, 0..247, or 255 for the
    // server itself. Does not connect yet. Errors: std::errc::invalid_argument, not_enough_memory.
    static Result<Client> tcp(std::string_view host, int port = MODBUS_TCP_DEFAULT_PORT, int unit = MODBUS_TCP_SLAVE)
    {
        auto c = detail::newTcp(host, port);
        if (!c)
            return unexpected<Error>(c.error());
        return make(std::move(*c), unit, false);
    }

    // device: "/dev/ttyUSB0", "COM3", from COM10 up "\\\\.\\COM10". dataBits: 5..8, stopBits: 1 or 2,
    // unit: 0..247. Does not open the port yet. Errors: std::errc::invalid_argument (C also prints the reason
    // to stderr), not_enough_memory.
    static Result<Client> rtu(std::string_view device, int baud, Parity parity, int dataBits, int stopBits, int unit)
    {
        if (device.find('\0') != device.npos)
            return detail::fail(std::errc::invalid_argument);
        const std::string name(device);
        detail::clearError();
        detail::Context c(modbus_new_rtu(name.c_str(), baud, static_cast<char>(parity), dataBits, stopBits));
        if (!c)
            return detail::fail(detail::lastError());
        return make(std::move(c), unit, true); // C needs the unit: without one it asserts, or sends 255
    }

    // Opens the connection, after closing the one that is open. Over TCP it waits for each address of the host
    // up to the response timeout (on Windows for an IPv6 address as long as the system decides).
    // Errors: what the system says; an unknown host is std::errc::connection_refused, as in C.
    Result<void> connect()
    {
        close(); // C would leak a serial port that is already open
        detail::clearError();
        if (modbus_connect(ctx_.get()) == -1)
            return detail::fail(detail::lastError());
#ifdef _WIN32
        if (serial_) // 3.2.0 receives nothing while its socket number is -1, and a serial port never sets it
            modbus_set_socket(ctx_.get(), 0);
#endif
        connected_ = true;
        return {};
    }

    void close() noexcept
    {
        modbus_close(ctx_.get());
        connected_ = false;
    }

    bool isConnected() const noexcept { return ctx_ && connected_; }

    // The device to talk to: 0..247, over TCP also 255. 0 is a broadcast, which nobody answers on a serial
    // line, so a write there is sent but gives std::errc::timed_out. Set a response timeout longer than the sending
    // takes: devices know the end of a frame by the silence after it. Errors: std::errc::invalid_argument.
    Result<void> setUnit(int unit)
    {
        detail::clearError();
        if (modbus_set_slave(ctx_.get(), unit) == -1)
            return detail::fail(detail::lastError());
        return {};
    }

    // How long to wait for the beginning of the answer (0.5 s at first), over 0 and up to 24 days. After that,
    // C allows up to 0.5 s of silence between two parts of it. Errors: std::errc::invalid_argument.
    Result<void> setResponseTimeout(std::chrono::microseconds t)
    {
        return detail::setTimeout(ctx_.get(), t, modbus_set_response_timeout);
    }

    // Reading: `count` values from address `addr`. Coils and discrete inputs are 0 or 1, one per element.
    // Limits: 1..2000 bits, 1..125 registers. Errors of every read and write: errc::illegal_data_value (count),
    // errc::illegal_data_address, any other exception sent by the device, errc::bad_data and the like (broken
    // answer), std::errc::timed_out, connection_reset, not_connected, invalid_argument, other system errors.
    Result<std::vector<std::uint8_t>> readCoils(int addr, int count) { return readBits(addr, count, modbus_read_bits); }
    Result<std::vector<std::uint8_t>> readDiscreteInputs(int addr, int count)
    {
        return readBits(addr, count, modbus_read_input_bits);
    }
    Result<std::vector<std::uint16_t>> readHoldingRegisters(int addr, int count)
    {
        return readRegisters(addr, count, modbus_read_registers);
    }
    Result<std::vector<std::uint16_t>> readInputRegisters(int addr, int count)
    {
        return readRegisters(addr, count, modbus_read_input_registers);
    }

    // Writing. After an error other than a Modbus exception the device may or may not have done it.
    Result<void> writeCoil(int addr, bool on)
    {
        return exchange(isAddress(addr), [&](modbus_t* c) { return modbus_write_bit(c, addr, on); });
    }
    Result<void> writeRegister(int addr, std::uint16_t value)
    {
        return exchange(isAddress(addr), [&](modbus_t* c) { return modbus_write_register(c, addr, value); });
    }
    // The overloads with a list are for {0, 5}: nonstd::span takes that for a null pointer and a length.
    //
    // 1..1968 coils, one per element: 0 is off, anything else on.
    Result<void> writeCoils(int addr, span<const std::uint8_t> values)
    {
        return exchange(isAddress(addr),
                        [&](modbus_t* c) { return modbus_write_bits(c, addr, size(values), data(values)); });
    }
    Result<void> writeCoils(int addr, std::initializer_list<std::uint8_t> values)
    {
        return writeCoils(addr, span<const std::uint8_t>(values.begin(), values.size()));
    }
    // 1..123 registers.
    Result<void> writeRegisters(int addr, span<const std::uint16_t> values)
    {
        return exchange(isAddress(addr),
                        [&](modbus_t* c) { return modbus_write_registers(c, addr, size(values), data(values)); });
    }
    Result<void> writeRegisters(int addr, std::initializer_list<std::uint16_t> values)
    {
        return writeRegisters(addr, span<const std::uint16_t>(values.begin(), values.size()));
    }

    // One request (function 0x17): the device writes 1..121 holding registers, then reads 1..125 of them.
    // As in C, a count below 1 is std::errc::invalid_argument here.
    Result<std::vector<std::uint16_t>> writeAndReadRegisters(int writeAddr, span<const std::uint16_t> values, int readAddr,
                                                             int readCount)
    {
        std::vector<std::uint16_t> out(MODBUS_MAX_WR_READ_REGISTERS);
        const auto r = exchange(isAddress(writeAddr) && isAddress(readAddr), [&](modbus_t* c) {
            return modbus_write_and_read_registers(c, writeAddr, size(values), data(values), readAddr, readCount, out.data());
        });
        if (!r)
            return unexpected<Error>(r.error());
        out.resize(static_cast<std::size_t>(readCount));
        return out;
    }
    Result<std::vector<std::uint16_t>> writeAndReadRegisters(int writeAddr, std::initializer_list<std::uint16_t> values,
                                                             int readAddr, int readCount)
    {
        return writeAndReadRegisters(writeAddr, span<const std::uint16_t>(values.begin(), values.size()), readAddr, readCount);
    }

private:
    Client(detail::Context c, bool serial) : ctx_(std::move(c)), serial_(serial) {}

    static Result<Client> make(detail::Context c, int unit, bool serial)
    {
        Client client(std::move(c), serial);
        if (const auto r = client.setUnit(unit); !r)
            return unexpected<Error>(r.error());
        return client;
    }

    static bool isAddress(int addr) noexcept { return addr >= 0 && addr <= 0xFFFF; } // C would send the low 16 bits

    template <class T>
    static int size(span<const T> s) noexcept // INT_MAX is over every limit, so C refuses it
    {
        return s.size() > INT_MAX ? INT_MAX : static_cast<int>(s.size());
    }
    template <class T>
    static const T* data(span<const T> s) noexcept // C has another error for NULL than for a count of 0
    {
        static const T none{};
        return s.empty() ? &none : s.data();
    }

    // Not modbus_flush() on POSIX: it also drops what is still being sent, the end of a long broadcast. Nor tcflush():
    // <termios.h> would bring macros like B0 and ECHO into every program.
    void discardInput() noexcept
    {
#ifdef _WIN32
        modbus_flush(ctx_.get());
#else
        char buffer[256];
        while (::read(modbus_get_socket(ctx_.get()), buffer, sizeof buffer) > 0) { // C opens the port non-blocking
        }
#endif
    }

    // One request and its answer. `call` returns the number of values or -1, as the C functions do.
    template <class Call>
    Result<void> exchange(bool addressOk, Call call)
    {
        if (!ctx_)
            return detail::fail(std::errc::invalid_argument);
        if (!connected_)
            return detail::fail(std::errc::not_connected);
        if (!addressOk)
            return detail::fail(errc::illegal_data_address);
        if (serial_) // RTU has no transaction number: an answer that came after its timeout would pass for this one
            discardInput();
        detail::clearError();
        if (call(ctx_.get()) > 0) // 0: Windows took no byte of the request for the serial port within its time limit
            return {};
        const std::error_code e = detail::lastError();
        // After a Modbus exception, or when C refused the arguments, the connection is in step. Otherwise it may not
        // be. For a serial port the flush above mends that, but not a failure of the port itself.
        const bool keep = e.category() == category()
                              ? serial_ || e.value() <= EMBXGTAR
                              : e == std::make_error_code(std::errc::invalid_argument) || (serial_ && e == std::errc::timed_out);
        if (!keep)
            close();
        return detail::fail(e);
    }

    // The buffers have room for the largest count, so C can check `count` itself.
    Result<std::vector<std::uint8_t>> readBits(int addr, int count, int (*read)(modbus_t*, int, int, std::uint8_t*))
    {
        std::vector<std::uint8_t> out(MODBUS_MAX_READ_BITS, 0xFF);
        const auto r = exchange(isAddress(addr), [&](modbus_t* c) {
            const int n = read(c, addr, count, out.data());
            return n > 0 && out[0] > 1 ? 0 : n; // C returns `count` also when nothing was sent (0 in exchange())
        });
        if (!r)
            return unexpected<Error>(r.error());
        out.resize(static_cast<std::size_t>(count));
        return out;
    }

    Result<std::vector<std::uint16_t>> readRegisters(int addr, int count, int (*read)(modbus_t*, int, int, std::uint16_t*))
    {
        std::vector<std::uint16_t> out(MODBUS_MAX_READ_REGISTERS);
        const auto r = exchange(isAddress(addr), [&](modbus_t* c) { return read(c, addr, count, out.data()); });
        if (!r)
            return unexpected<Error>(r.error());
        out.resize(static_cast<std::size_t>(count));
        return out;
    }

    detail::Context ctx_;
    bool serial_;
    bool connected_ = false; // C cannot tell for a serial port on Windows
};

// The values a Server serves. Owns a modbus_mapping_t; move-only. All values are 0 at first.
class Mapping {
public:
    // {start, count} of each table, {} for none, e.g. create({0, 16}, {}, {100, 10}, {}).
    // Errors: std::errc::invalid_argument (not within 0..65535), not_enough_memory.
    static Result<Mapping> create(Block coils, Block discreteInputs, Block holdingRegisters, Block inputRegisters)
    {
        for (const Block& b : {coils, discreteInputs, holdingRegisters, inputRegisters})
            if (b.start < 0 || b.start > 65536 || b.count < 0 || b.count > 65536 - b.start)
                return detail::fail(std::errc::invalid_argument);
        const auto u = [](int n) { return static_cast<unsigned>(n); };
        detail::clearError();
        Mapping m(modbus_mapping_new_start_address(u(coils.start), u(coils.count), u(discreteInputs.start),
                                                   u(discreteInputs.count), u(holdingRegisters.start),
                                                   u(holdingRegisters.count), u(inputRegisters.start),
                                                   u(inputRegisters.count)));
        if (!m.map_)
            return detail::fail(detail::lastError());
        return m;
    }

    // The tables: element 0 is the value at Block::start. Valid as long as this object or the one it was moved
    // to; empty after a move from it. Put only 0 or 1 in the bits: C would mix other values into their neighbours.
    // Server::reply reads and writes them, so do not touch them from another thread at that time.
    span<std::uint8_t> coils() const noexcept { return table(&modbus_mapping_t::tab_bits, &modbus_mapping_t::nb_bits); }
    span<std::uint8_t> discreteInputs() const noexcept
    {
        return table(&modbus_mapping_t::tab_input_bits, &modbus_mapping_t::nb_input_bits);
    }
    span<std::uint16_t> holdingRegisters() const noexcept
    {
        return table(&modbus_mapping_t::tab_registers, &modbus_mapping_t::nb_registers);
    }
    span<std::uint16_t> inputRegisters() const noexcept
    {
        return table(&modbus_mapping_t::tab_input_registers, &modbus_mapping_t::nb_input_registers);
    }

private:
    friend class Server;
    explicit Mapping(modbus_mapping_t* m) : map_(m) {}

    template <class T>
    span<T> table(T* modbus_mapping_t::*values, int modbus_mapping_t::*count) const noexcept
    {
        return map_ ? span<T>(map_.get()->*values, static_cast<std::size_t>(map_.get()->*count)) : span<T>();
    }

    std::unique_ptr<modbus_mapping_t, detail::Free> map_;
};

// Server (Modbus slave) over TCP, for one client at a time: accept(), then receive() and reply() in a loop until
// one of them fails, then accept() again. Move-only; after a move from it every call gives invalid_argument.
// Every error of receive() and reply() closes the connection with the client, except reply() without a request or
// with a Mapping that was moved from.
// Modbus has no passwords: whoever can connect can write.
class Server {
public:
    // Starts to listen on one address: "127.0.0.1", "0.0.0.0" (every IPv4 address), "::", ...
    // port 0: a free one, see port(). Errors: std::errc::invalid_argument, address_in_use, permission_denied, ...
    // On Windows a port in use is not an error: C sets SO_REUSEADDR, which lets two programs share it there.
    static Result<Server> listen(std::string_view host, int port = MODBUS_TCP_DEFAULT_PORT)
    {
        auto c = detail::newTcp(host, port);
        if (!c)
            return unexpected<Error>(c.error());
        Server server(std::make_unique<State>());
        State& s = *server.state_;
        s.ctx = std::move(*c);
        detail::clearError();
        s.listener = modbus_tcp_pi_listen(s.ctx.get(), 1);
        // sockaddr_in and sockaddr_in6 both keep the port in bytes 2 and 3, the high one first.
        alignas(8) unsigned char address[128] = {};
#ifdef _WIN32
        using Socket = SOCKET;
        int length = sizeof address;
#else
        using Socket = int;
        socklen_t length = sizeof address;
#endif
        if (s.listener == -1 ||
            getsockname(static_cast<Socket>(s.listener), reinterpret_cast<sockaddr*>(address), &length) != 0)
            return detail::fail(detail::lastError());
        s.port = address[2] << 8 | address[3];
        return server;
    }

    int port() const noexcept { return state_ ? state_->port : 0; }

    bool isConnected() const noexcept { return state_ && state_->connected; }

    // Waits for a client, without a time limit, after closing the connection with the previous one.
    Result<void> accept()
    {
        if (!state_)
            return detail::fail(std::errc::invalid_argument);
        drop();
        detail::clearError();
        if (modbus_tcp_pi_accept(state_->ctx.get(), &state_->listener) == -1)
            return detail::fail(detail::lastError());
        state_->connected = true;
        return {};
    }

    // How long receive() waits for a request, up to 24 days; 0, as at first: without a limit, so a client that
    // stays connected and silent keeps the server from everyone else. Errors: std::errc::invalid_argument.
    Result<void> setReceiveTimeout(std::chrono::microseconds t)
    {
        return detail::setTimeout(state_ ? state_->ctx.get() : nullptr, t, modbus_set_indication_timeout);
    }

    // Waits for a request and gives its frame: 7 bytes of header (the last one is the unit, which C does not
    // check), the function code, its data. Valid until the next call. Errors: std::errc::connection_reset (the
    // client has gone), timed_out, not_connected, invalid_argument, errc::bad_data, other system errors.
    Result<span<const std::uint8_t>> receive()
    {
        if (!isConnected())
            return detail::fail(state_ ? std::errc::not_connected : std::errc::invalid_argument);
        state_->size = 0;
        detail::clearError();
        const int n = modbus_receive(state_->ctx.get(), state_->request.data());
        if (n <= 0)
            return broken();
        state_->size = n;
        return span<const std::uint8_t>(state_->request.data(), static_cast<std::size_t>(n));
    }

    // Does what the last request says on `m` and sends the answer; a request `m` cannot fulfil gets a Modbus
    // exception, which is not an error here. Once per request: the second time gives errc::bad_data. After a wrong
    // count or an unknown function C first waits 0.5 s and throws away what else came in.
    Result<void> reply(Mapping& m)
    {
        if (!state_ || !m.map_)
            return detail::fail(std::errc::invalid_argument);
        if (!state_->connected)
            return detail::fail(std::errc::not_connected);
        if (state_->size == 0)
            return detail::fail(errc::bad_data);
        detail::clearError();
        if (modbus_reply(state_->ctx.get(), state_->request.data(), std::exchange(state_->size, 0), m.map_.get()) <= 0)
            return broken();
        return {};
    }

private:
    struct State {
        detail::Context ctx;
        int listener = -1;
        int port = 0;
        bool connected = false;
        int size = 0; // of the request not answered yet
        std::array<std::uint8_t, MODBUS_TCP_MAX_ADU_LENGTH> request{};
        ~State()
        {
            if (listener == -1)
                return;
#ifdef _WIN32
            closesocket(static_cast<SOCKET>(listener));
#else
            ::close(listener);
#endif
        }
    };
    explicit Server(std::unique_ptr<State> s) : state_(std::move(s)) {}

    void drop() noexcept
    {
        modbus_close(state_->ctx.get());
        state_->connected = false;
        state_->size = 0;
    }

    unexpected<Error> broken()
    {
        const std::error_code e = detail::lastError();
        drop();
        return detail::fail(e);
    }

    std::unique_ptr<State> state_; // the C calls and receive()'s span keep pointing here after a move
};

}} // namespace modbus::cxx23 or modbus::cxx17
