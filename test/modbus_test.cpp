#undef NDEBUG // keep asserts in Release builds
#include <modbus.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#ifdef _MSC_VER
#include <crtdbg.h>
#include <cstdlib>
#endif
#ifndef _WIN32
#include <arpa/inet.h>
#include <cstdlib>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#endif

// The wrapper must behave exactly like the C API, above all when the other side sends nonsense. Every case runs
// twice, on the raw C API and on the wrapper, and compares the error (code and category) and the data.
// Deliberate differences (fixes):
//  1. A failed exchange over TCP, other than a Modbus exception, closes the connection. C keeps it, and after
//     one late answer every later call gets the answer to the call before it: EMBBADDATA without end.
//     A serial port is closed only when the system reports an error other than a timeout, e.g. it was unplugged.
//  2. Before connect() and after close(): std::errc::not_connected, checked first. C sends to socket -1: EBADF
//     on POSIX, on Windows errno is not set at all.
//  3. An address outside 0..65535: errc::illegal_data_address. C sends its low 16 bits, so it reads or writes
//     another place.
//  4. An empty span with data() == nullptr has the same error as any count of 0. C: EINVAL for NULL.
//  5. More than INT_MAX values: errc::illegal_data_value, instead of wrapping to a small count.
//  6. connect() closes the open connection first. C keeps the old one when the new one fails, and leaks a serial port.
//  7. Mapping: a table that does not fit in 0..65535 is EINVAL. C checks only its length.
//  8. Exception codes without a text in C (0 and 9) say "Unknown Modbus error" instead of strerror()'s text.
//  9. Timeouts over 24 days are EINVAL.
// 10. An empty host is EINVAL. C: "this computer" for a client on Windows, "every address" for a server.
// 11. Server: an error of receive() or reply() closes the connection; accept() closes the previous one, C leaks it.
// 12. RTU: input that came in before the request is thrown away. C takes a late answer for the right one.
// RTU is compared over a pseudo-terminal, on Windows over a named pipe; no test uses a real serial port.

using Bytes = std::vector<std::uint8_t>;
using Values = std::vector<int>;
using namespace std::chrono_literals;

namespace {

#ifdef _WIN32
using RawSocket = SOCKET;
using Length = int;
constexpr int sendFlags = 0;
constexpr int sendEnd = SD_SEND;
int closeRaw(RawSocket s) { return closesocket(s); }
#else
using RawSocket = int;
using Length = socklen_t;
constexpr int sendFlags = MSG_NOSIGNAL;
constexpr int sendEnd = SHUT_WR;
int closeRaw(RawSocket s) { return ::close(s); }
#endif

// A raw TCP socket on 127.0.0.1: the other side, which can send anything.
class Raw {
public:
    static Raw listen([[maybe_unused]] bool exclusive = false, int port = 0)
    {
        Raw r(::socket(AF_INET, SOCK_STREAM, 0));
#ifdef _WIN32
        const int on = exclusive;
        assert(setsockopt(r.s_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&on), sizeof on) == 0);
#endif
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(static_cast<std::uint16_t>(port));
        assert(::bind(r.s_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        assert(::listen(r.s_, 8) == 0);
        return r;
    }
    static Raw connect(int port)
    {
        Raw r(::socket(AF_INET, SOCK_STREAM, 0));
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(static_cast<std::uint16_t>(port));
        assert(::connect(r.s_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
        return r;
    }
    Raw(Raw&& o) noexcept : s_(o.s_), open_(std::exchange(o.open_, false)) {}
    ~Raw() { close(); }

    int port() const
    {
        sockaddr_in a{};
        Length n = sizeof a;
        assert(getsockname(s_, reinterpret_cast<sockaddr*>(&a), &n) == 0);
        return ntohs(a.sin_port);
    }
    Raw accept() const { return Raw(::accept(s_, nullptr, nullptr)); }
    void send(const Bytes& b) const
    {
        const auto n = ::send(s_, reinterpret_cast<const char*>(b.data()), static_cast<Length>(b.size()), sendFlags);
        assert(n >= 0 && static_cast<std::size_t>(n) == b.size());
    }
    void endOfData() const { assert(shutdown(s_, sendEnd) == 0); }
    // Up to n bytes; fewer only at the end of the data.
    Bytes read(std::size_t n) const
    {
        Bytes out;
        while (out.size() < n) {
            char buf[512];
            const auto got = ::recv(s_, buf, static_cast<Length>(std::min<std::size_t>(sizeof buf, n - out.size())), 0);
            assert(got >= 0);
            if (got == 0)
                break;
            out.insert(out.end(), buf, buf + got);
        }
        return out;
    }
    Bytes readFrame() const // a whole Modbus TCP frame, by the length in its header
    {
        Bytes frame = read(6);
        assert(frame.size() == 6);
        const Bytes rest = read(static_cast<std::size_t>(frame[4] << 8 | frame[5]));
        frame.insert(frame.end(), rest.begin(), rest.end());
        return frame;
    }
    void close()
    {
        if (std::exchange(open_, false))
            closeRaw(s_);
    }

private:
    explicit Raw(RawSocket s) : s_(s)
    {
#ifdef _WIN32
        assert(s != INVALID_SOCKET);
#else
        assert(s >= 0);
#endif
    }
    RawSocket s_;
    bool open_ = true;
};

// ---- What a call gave: an error (value and category), or values.

struct Outcome {
    int code = 0; // 0: success
    std::string category;
    Values values;
    bool operator==(const Outcome& o) const { return code == o.code && category == o.category && values == o.values; }
};

Outcome outcome(const modbus::Error& e)
{
    assert(e.code && !e.message.empty() && e.message == e.code.message());
    return {e.code.value(), e.code.category().name(), {}};
}
Outcome outcome(const modbus::Result<void>& r) { return r ? Outcome{} : outcome(r.error()); }
template <class T>
Outcome outcome(const modbus::Result<std::vector<T>>& r)
{
    return r ? Outcome{0, "", Values(r->begin(), r->end())} : outcome(r.error());
}

void clearC()
{
    errno = 0;
#ifdef _WIN32
    WSASetLastError(0);
#endif
}

#ifdef _WIN32
const std::pair<int, std::errc> winsock[] = {
    {WSAEINTR, std::errc::interrupted},           {WSAEACCES, std::errc::permission_denied},
    {WSAEMFILE, std::errc::too_many_files_open},  {WSAEWOULDBLOCK, std::errc::operation_would_block},
    {WSAENOTSOCK, std::errc::not_a_socket},       {WSAEHOSTUNREACH, std::errc::host_unreachable},
    {WSAENETDOWN, std::errc::network_down},       {WSAEAFNOSUPPORT, std::errc::address_family_not_supported},
    {WSAEADDRINUSE, std::errc::address_in_use},   {WSAEADDRNOTAVAIL, std::errc::address_not_available},
    {WSAENETRESET, std::errc::network_reset},     {WSAENETUNREACH, std::errc::network_unreachable},
    {WSAECONNRESET, std::errc::connection_reset}, {WSAECONNABORTED, std::errc::connection_aborted},
    {WSAENOTCONN, std::errc::not_connected},      {WSAENOBUFS, std::errc::no_buffer_space},
    {WSAETIMEDOUT, std::errc::timed_out},         {WSAESHUTDOWN, std::errc::broken_pipe},
    {WSAECONNREFUSED, std::errc::connection_refused},
};
#endif

// The error of a C call that returned -1, read the way its documentation and source say.
Outcome cError()
{
#ifdef _WIN32
    if (errno == 0) {
        const int e = WSAGetLastError();
        for (const auto& [from, to] : winsock)
            if (e == from)
                return {static_cast<int>(to), "generic", {}};
        return {e, "system", {}};
    }
#endif
    return {errno, errno > MODBUS_ENOBASE - 1 ? "modbus" : "generic", {}};
}

void staleErrors() // what an earlier call left must not show up in a later error
{
    errno = EINTR;
#ifdef _WIN32
    WSASetLastError(WSAEACCES);
#endif
}

[[noreturn]] void mismatch(const std::string& what, const Outcome& c, const Outcome& cpp)
{
    std::fprintf(stderr, "%s: C gives %d (%s), %zu values; the wrapper %d (%s), %zu values\n", what.c_str(), c.code,
                 c.category.c_str(), c.values.size(), cpp.code, cpp.category.c_str(), cpp.values.size());
    std::abort();
}

struct ContextC {
    modbus_t* c;
    explicit ContextC(int port) : c(modbus_new_tcp_pi("127.0.0.1", std::to_string(port).c_str())) { assert(c); }
    ~ContextC()
    {
        modbus_close(c);
        modbus_free(c);
    }
    ContextC(const ContextC&) = delete;
};

modbus::Client newClient(int port) { return modbus::orThrow(modbus::Client::tcp("127.0.0.1", port)); }

// ---- The operations of a client, each in C and in C++.

struct Op {
    std::string name;
    Bytes answer; // the right one, from the function code on
    Values values;
    std::function<Outcome(modbus_t*)> c;
    std::function<Outcome(modbus::Client&)> cpp;
};

template <class T>
Outcome cRead(modbus_t* c, int (*f)(modbus_t*, int, int, T*), int addr, int count)
{
    T out[2048];
    clearC();
    const int n = f(c, addr, count, out);
    return n == -1 ? cError() : Outcome{0, "", Values(out, out + n)};
}
Outcome cWrite(int rc) { return rc == -1 ? cError() : Outcome{}; }

const Bytes coils = {1, 0, 7, 0xFF, 0, 0, 0, 1, 0, 1};
const std::vector<std::uint16_t> registers = {0x1234, 0xFFFF};

std::vector<Op> ops(int addr = 0x0102, int count = 10)
{
    const auto a1 = static_cast<std::uint8_t>(addr >> 8), a2 = static_cast<std::uint8_t>(addr);
    return {
        {"readCoils", {1, 2, 0xCD, 0x02}, {1, 0, 1, 1, 0, 0, 1, 1, 0, 1},
         [=](modbus_t* c) { return cRead(c, modbus_read_bits, addr, count); },
         [=](modbus::Client& c) { return outcome(c.readCoils(addr, count)); }},
        {"readDiscreteInputs", {2, 2, 0x01, 0xFE}, {1, 0, 0, 0, 0, 0, 0, 0, 0, 1}, // C ignores the spare bits
         [=](modbus_t* c) { return cRead(c, modbus_read_input_bits, addr, count); },
         [=](modbus::Client& c) { return outcome(c.readDiscreteInputs(addr, count)); }},
        {"readHoldingRegisters", {3, 20, 0, 1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0, 7, 0, 8, 0xFF, 0xFF, 0x12, 0x34},
         {1, 2, 3, 4, 5, 6, 7, 8, 0xFFFF, 0x1234},
         [=](modbus_t* c) { return cRead(c, modbus_read_registers, addr, count); },
         [=](modbus::Client& c) { return outcome(c.readHoldingRegisters(addr, count)); }},
        {"readInputRegisters", {4, 20, 0, 1, 0, 2, 0, 3, 0, 4, 0, 5, 0, 6, 0, 7, 0, 8, 0xFF, 0xFF, 0x12, 0x34},
         {1, 2, 3, 4, 5, 6, 7, 8, 0xFFFF, 0x1234},
         [=](modbus_t* c) { return cRead(c, modbus_read_input_registers, addr, count); },
         [=](modbus::Client& c) { return outcome(c.readInputRegisters(addr, count)); }},
        {"writeCoil on", {5, a1, a2, 0xFF, 0}, {},
         [=](modbus_t* c) { return clearC(), cWrite(modbus_write_bit(c, addr, 1)); },
         [=](modbus::Client& c) { return outcome(c.writeCoil(addr, true)); }},
        {"writeCoil off", {5, a1, a2, 0, 0}, {},
         [=](modbus_t* c) { return clearC(), cWrite(modbus_write_bit(c, addr, 0)); },
         [=](modbus::Client& c) { return outcome(c.writeCoil(addr, false)); }},
        {"writeRegister", {6, a1, a2, 0xAB, 0xCD}, {},
         [=](modbus_t* c) { return clearC(), cWrite(modbus_write_register(c, addr, 0xABCD)); },
         [=](modbus::Client& c) { return outcome(c.writeRegister(addr, 0xABCD)); }},
        {"writeCoils", {15, a1, a2, 0, 10}, {},
         [=](modbus_t* c) { return clearC(), cWrite(modbus_write_bits(c, addr, 10, coils.data())); },
         [=](modbus::Client& c) { return outcome(c.writeCoils(addr, coils)); }},
        {"writeRegisters", {16, a1, a2, 0, 2}, {},
         [=](modbus_t* c) { return clearC(), cWrite(modbus_write_registers(c, addr, 2, registers.data())); },
         [=](modbus::Client& c) { return outcome(c.writeRegisters(addr, registers)); }},
        {"writeAndReadRegisters", {23, 6, 0, 1, 0xFF, 0xFE, 0x80, 0}, {1, 0xFFFE, 0x8000},
         [=](modbus_t* c) {
             std::uint16_t out[MODBUS_MAX_WR_READ_REGISTERS];
             clearC();
             const int n = modbus_write_and_read_registers(c, 7, 2, registers.data(), addr, 3, out);
             return n == -1 ? cError() : Outcome{0, "", Values(out, out + n)};
         },
         [=](modbus::Client& c) { return outcome(c.writeAndReadRegisters(7, registers, addr, 3)); }},
    };
}

// The answer to the first request of a connection (transaction number 1) of unit 255.
Bytes frame(const Bytes& pdu, std::uint8_t transaction = 1)
{
    Bytes f = {0, transaction, 0, 0, 0, static_cast<std::uint8_t>(pdu.size() + 1), 0xFF};
    f.insert(f.end(), pdu.begin(), pdu.end());
    return f;
}

// ---- Client against a raw socket. The answer is sent before the request, so one thread is enough; then comes
// the end of the data, so nothing ever waits for a timeout.

std::atomic<int> cases{0}, errors{0};

void compare(const Raw& listener, const Op& op, const Bytes& answer, const std::string& what)
{
    Outcome c, cpp;
    Bytes requestC, requestCpp;
    const bool good = answer == frame(op.answer);
    {
        ContextC raw(listener.port());
        assert(modbus_connect(raw.c) == 0);
        const Raw peer = listener.accept();
        peer.send(answer);
        peer.endOfData();
        c = op.c(raw.c);
        if (good)
            requestC = peer.readFrame();
    }
    auto client = newClient(listener.port());
    assert(!client.isConnected() && client.connect() && client.isConnected());
    const Raw peer = listener.accept();
    peer.send(answer);
    peer.endOfData();
    staleErrors();
    cpp = op.cpp(client);
    if (!(c == cpp))
        mismatch(op.name + ", " + what, c, cpp);
    if (good) {
        assert(cpp.code == 0 && cpp.values == op.values);
        requestCpp = peer.readFrame();
        assert(requestC == requestCpp && requestC[7] == op.answer[0]);
    }
    // Fix 1. A Modbus exception leaves the connection open, any other error closes it.
    const bool exception = cpp.category == "modbus" && cpp.code <= EMBXGTAR;
    assert(client.isConnected() == (cpp.code == 0 || exception));
    if (!client.isConnected())
        assert(op.cpp(client).code == ENOTCONN);
    ++cases;
    errors += cpp.code != 0;
}

void testAnswers()
{
    const auto test = [](const Op& op) {
        const Raw listener = Raw::listen();
        const Bytes good = frame(op.answer);
        compare(listener, op, good, "the right answer");
        for (std::size_t n = 0; n < good.size(); ++n)
            compare(listener, op, Bytes(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(n)), "cut to " + std::to_string(n));
        for (std::size_t i = 0; i < good.size(); ++i)
            for (const int value : {good[i] + 1, good[i] - 1, good[i] ^ 2, good[i] ^ 0x80, 0, 1, 0x7F, 0xFF}) {
                Bytes bad = good;
                bad[i] = static_cast<std::uint8_t>(value);
                const std::string what = "byte " + std::to_string(i) + " = " + std::to_string(bad[i]);
                if (bad != good)
                    compare(listener, op, bad, what);
                if (value > good[i]) {
                    bad.resize(300, 0xEE); // and more data than any frame holds
                    compare(listener, op, bad, what + ", then more data");
                }
            }
        for (int code = 0; code < 256; code += code < 13 || op.name == "readCoils" ? 1 : 81) {
            const auto e = static_cast<std::uint8_t>(code);
            compare(listener, op, frame({static_cast<std::uint8_t>(op.answer[0] | 0x80), e}), "exception " + std::to_string(code));
        }
        compare(listener, op, frame({static_cast<std::uint8_t>(op.answer[0] ^ 0x81), 2}), "exception for another function");
        for (const Op& other : ops())
            compare(listener, op, frame(other.answer), "the answer to " + other.name);
    };
    std::vector<std::thread> threads;
    for (const Op& op : ops())
        threads.emplace_back(test, op);
    for (std::thread& t : threads)
        t.join();
    std::printf("client, answers from a raw socket: same as C in %d cases (%d errors)\n", cases.load(), errors.load());
}

// Counts and addresses. Nothing may be sent when they are refused.
void testArguments()
{
    const Raw listener = Raw::listen();
    const auto run = [&](const Op& op, const Outcome* expected) {
        Outcome c;
        {
            ContextC raw(listener.port());
            assert(modbus_connect(raw.c) == 0);
            const Raw peer = listener.accept();
            peer.endOfData(); // a request that is sent gets ECONNRESET
            c = op.c(raw.c);
        }
        auto client = newClient(listener.port());
        assert(client.connect());
        const Raw peer = listener.accept();
        staleErrors();
        peer.endOfData();
        const Outcome cpp = op.cpp(client);
        if (!(cpp == (expected ? *expected : c)))
            mismatch(op.name, expected ? *expected : c, cpp);
        const bool refused = cpp.code != ECONNRESET;
        assert(client.isConnected() == refused);
        client.close();
        assert(peer.read(1).empty() == refused);
        return cpp;
    };

    for (const int count : {INT_MIN, -65535, -1, 0, 1, 125, 126, 2000, 2001, 65537, INT_MAX}) {
        const auto all = ops(0, count);
        for (std::size_t i = 0; i < 4; ++i) {
            const bool ok = count >= 1 && count <= (i < 2 ? 2000 : 125);
            assert(run(all[i], nullptr).code == (ok ? ECONNRESET : EMBXILVAL));
        }
        // Several errors at once: C knows only the wrong count.
        const Outcome address{EMBXILADD, "modbus", {}};
        run(ops(-1, count)[0], &address);
        run(ops(65536, count)[2], &address);
    }
    for (const Op& op : ops(65535, 1))
        assert(run(op, nullptr).code == ECONNRESET);
    const Outcome address{EMBXILADD, "modbus", {}}; // fix 3
    for (const int addr : {INT_MIN, -1, 65536, 65536 + 5, INT_MAX})
        for (const Op& op : ops(addr))
            run(op, &address);

    const Bytes bits(MODBUS_MAX_WRITE_BITS + 1, 1);
    const std::vector<std::uint16_t> regs(MODBUS_MAX_WRITE_REGISTERS + 1, 1);
    for (const int n : {0, 1, 1967, 1968, 1969}) {
        const Op op{"writeCoils", {}, {}, [&](modbus_t* c) { return clearC(), cWrite(modbus_write_bits(c, 0, n, bits.data())); },
                    [&](modbus::Client& c) { return outcome(c.writeCoils(0, {bits.data(), static_cast<std::size_t>(n)})); }};
        assert(run(op, nullptr).code == (n >= 1 && n <= 1968 ? ECONNRESET : EMBXILVAL));
    }
    for (const int n : {0, 1, 122, 123, 124}) {
        const Op op{"writeRegisters", {}, {},
                    [&](modbus_t* c) { return clearC(), cWrite(modbus_write_registers(c, 0, n, regs.data())); },
                    [&](modbus::Client& c) { return outcome(c.writeRegisters(0, {regs.data(), static_cast<std::size_t>(n)})); }};
        assert(run(op, nullptr).code == (n >= 1 && n <= 123 ? ECONNRESET : EMBXILVAL));
    }
    for (const int w : {0, 1, 121, 122})
        for (const int r : {INT_MIN, 0, 1, 125, 126, INT_MAX}) {
            const Op op{"writeAndReadRegisters", {}, {},
                        [&](modbus_t* c) {
                            std::uint16_t out[MODBUS_MAX_WR_READ_REGISTERS];
                            clearC();
                            return cWrite(modbus_write_and_read_registers(c, 0, w, regs.data(), 0, r, out));
                        },
                        [&](modbus::Client& c) {
                            return outcome(c.writeAndReadRegisters(0, {regs.data(), static_cast<std::size_t>(w)}, 0, r));
                        }};
            const int expected = w < 1 || r < 1 ? EINVAL : w > 121 || r > 125 ? EMBXILVAL : ECONNRESET;
            assert(run(op, nullptr).code == expected);
        }

    // Fixes 3 (the write address), 4 and 5: C is not asked, it would do something else.
    const auto only = [&](const char* name, std::function<Outcome(modbus::Client&)> f, int code, const char* category) {
        const Outcome expected{code, category, {}};
        run({name, {}, {}, [](modbus_t*) { return Outcome{}; }, std::move(f)}, &expected);
    };
    for (const int addr : {-1, 65536})
        only("write address", [&](modbus::Client& c) { return outcome(c.writeAndReadRegisters(addr, registers, 0, 1)); },
             EMBXILADD, "modbus");
    only("empty coils", [](modbus::Client& c) { return outcome(c.writeCoils(0, {})); }, EMBXILVAL, "modbus");
    only("empty registers", [](modbus::Client& c) { return outcome(c.writeRegisters(0, {})); }, EMBXILVAL, "modbus");
    if constexpr (sizeof(std::size_t) > 4) {
        const std::size_t huge = (std::size_t{UINT_MAX} + 1) + 1; // 1 as an int; refused before any value is read
        only("huge coils", [&](modbus::Client& c) { return outcome(c.writeCoils(0, {bits.data(), huge})); }, EMBXILVAL, "modbus");
        only("huge registers", [&](modbus::Client& c) { return outcome(c.writeRegisters(0, {regs.data(), huge})); },
             EMBXILVAL, "modbus");
    }
    std::printf("client, arguments: ok\n");
}

// Before connect(), after close(), after a move; creating; connecting to nothing.
void testStates()
{
    const Raw listener = Raw::listen();
    const auto notConnected = [](modbus::Client& c) {
        assert(!c.isConnected());
        for (const int addr : {0, -1}) // fix 2: checked before the address and the count
            for (const Op& op : ops(addr, 0)) {
                staleErrors();
                assert(op.cpp(c) == (Outcome{ENOTCONN, "generic", {}}));
            }
    };
    auto a = newClient(listener.port());
    notConnected(a);
    a.close(); // twice, and without connect(): nothing happens
    a.close();
    assert(a.connect());
    a.close();
    notConnected(a);

    assert(a.connect());
    modbus::Client b = std::move(a);
    assert(b.isConnected() && !a.isConnected());
    for (const Op& op : ops())
        assert(op.cpp(a) == (Outcome{EINVAL, "generic", {}}));
    for (const auto& r : {a.connect(), a.setUnit(1), a.setResponseTimeout(1s)})
        assert(!r && r.error().code == std::errc::invalid_argument);
    a.close();
    a = std::move(b); // alive again
    assert(a.isConnected() && !b.isConnected());

    // Fix 6: a new connection, not a second one next to the old.
    const Raw first = listener.accept(), second = listener.accept();
    assert(first.read(1).empty()); // closed by a.close() above
    assert(a.connect());
    assert(second.read(1).empty());

    // Fix 6 again: the new connection fails, and the old one is closed all the same. C would keep it.
    Raw closing = Raw::listen();
    auto d = newClient(closing.port());
    assert(d.setResponseTimeout(50ms) && d.connect());
    const Raw old = closing.accept();
    closing.close();
    assert(!d.connect() && !d.isConnected());
    assert(old.read(1).empty());

    // The unit goes into the request; C and the wrapper accept the same ones.
    ContextC raw(listener.port());
    for (const int unit : {INT_MIN, -1, 0, 1, 246, 247, 248, 254, 255, 256, INT_MAX}) {
        clearC();
        const Outcome c = cWrite(modbus_set_slave(raw.c, unit));
        staleErrors();
        assert(outcome(a.setUnit(unit)) == c);
        const auto created = modbus::Client::tcp("127.0.0.1", 502, unit);
        assert((created ? Outcome{} : outcome(created.error())) == c);
        assert((c.code == 0) == ((unit >= 0 && unit <= 247) || unit == 255));
    }
    assert(a.setUnit(17) && a.connect());
    const Raw third = listener.accept(), fourth = listener.accept();
    fourth.endOfData();
    assert(!a.writeRegister(1, 2));
    assert(fourth.readFrame()[6] == 17);

    for (const std::string& host : {std::string(), std::string("127.0.0.1\0.example", 18)}) { // fix 10
        assert(modbus::Client::tcp(host).error().code == std::errc::invalid_argument);
        assert(modbus::Server::listen(host, 0).error().code == std::errc::invalid_argument);
    }
    for (const int port : {INT_MIN, -1, 65536, INT_MAX}) {
        assert(modbus::Client::tcp("127.0.0.1", port).error().code == std::errc::invalid_argument);
        assert(modbus::Server::listen("127.0.0.1", port).error().code == std::errc::invalid_argument);
    }

    // Nobody listens, and a name too long to be asked for: the same errors as C. (On Windows C does not see that
    // a connection was refused and waits for the timeout.)
    const int dead = [] { return Raw::listen().port(); }();
    ContextC nobody(dead);
    clearC();
    assert(modbus_connect(nobody.c) == -1);
    const Outcome refused = cError();
    auto client = newClient(dead);
    staleErrors();
    assert(outcome(client.connect()) == refused && !client.isConnected());
    notConnected(client);

    const std::string longName(300, 'a');
    modbus_t* unknown = modbus_new_tcp_pi(longName.c_str(), "502");
    clearC();
    assert(modbus_connect(unknown) == -1);
    const Outcome noHost = cError();
    modbus_free(unknown);
    auto lost = modbus::orThrow(modbus::Client::tcp(longName));
    assert(outcome(lost.connect()) == noHost && lost.connect().error().code == std::errc::connection_refused);
    std::printf("client, states: ok\n");
}

// {0, 5} is two values. As a span alone it would be a null pointer and a length in C++17, and end the program.
void testLists()
{
    const Raw listener = Raw::listen();
    const std::uint8_t bits[] = {0, 5};
    const std::uint16_t regs[] = {0, 5};
    std::uint16_t out[1];
    const std::pair<std::function<void(modbus_t*)>, std::function<void(modbus::Client&)>> calls[] = {
        {[&](modbus_t* c) { modbus_write_bits(c, 10, 2, bits); }, [](modbus::Client& c) { (void)c.writeCoils(10, {0, 5}); }},
        {[&](modbus_t* c) { modbus_write_registers(c, 10, 2, regs); },
         [](modbus::Client& c) { (void)c.writeRegisters(10, {0, 5}); }},
        {[&](modbus_t* c) { modbus_write_and_read_registers(c, 10, 2, regs, 20, 1, out); },
         [](modbus::Client& c) { (void)c.writeAndReadRegisters(10, {0, 5}, 20, 1); }},
    };
    for (const auto& [callC, callCpp] : calls) {
        ContextC raw(listener.port());
        assert(modbus_connect(raw.c) == 0);
        const Raw peerC = listener.accept();
        peerC.endOfData();
        callC(raw.c);
        auto client = newClient(listener.port());
        assert(client.connect());
        const Raw peerCpp = listener.accept();
        peerCpp.endOfData();
        callCpp(client);
        assert(peerC.readFrame() == peerCpp.readFrame());
    }
    std::printf("client, {0, 5} as values: ok\n");
}

// Fix 1: the answer to request 1 comes after its timeout.
void testLateAnswer()
{
    const Raw listener = Raw::listen();
    const Bytes one = {3, 2, 0, 1}, two = {3, 2, 0, 2}, three = {3, 2, 0, 3};
    {
        ContextC raw(listener.port());
        assert(modbus_set_response_timeout(raw.c, 0, 50000) == 0 && modbus_connect(raw.c) == 0);
        const Raw peer = listener.accept();
        assert(cRead(raw.c, modbus_read_registers, 0, 1).code == ETIMEDOUT);
        peer.send(frame(one, 1));
        peer.send(frame(two, 2));
        peer.send(frame(three, 3));
        assert(cRead(raw.c, modbus_read_registers, 0, 1).code == EMBBADDATA); // gets 1
        assert(cRead(raw.c, modbus_read_registers, 0, 1).code == EMBBADDATA); // gets 2, and so on without end
    }
    auto client = newClient(listener.port());
    assert(client.setResponseTimeout(50ms) && client.connect());
    const Raw peer = listener.accept();
    const auto late = client.readHoldingRegisters(0, 1);
    assert(!late && late.error().code == std::errc::timed_out && !client.isConnected());
    // The connection is closed, so `peer` could only send into nothing. The next one starts clean.
    assert(client.connect());
    const Raw next = listener.accept();
    next.send(frame(two, 2));
    assert(client.readHoldingRegisters(0, 1).value() == std::vector<std::uint16_t>{2});
    next.send(frame(three, 3));
    assert(client.readHoldingRegisters(0, 1).value() == std::vector<std::uint16_t>{3});

    // A Modbus exception keeps the connection, and the next request works.
    next.send(frame({0x83, 6}, 4));
    assert(client.readHoldingRegisters(0, 1).error().code == modbus::errc::server_busy);
    next.send(frame(one, 5));
    assert(client.readHoldingRegisters(0, 1).value() == std::vector<std::uint16_t>{1});

    // The beginning of an answer, then silence: C waits 0.5 s more.
    const Bytes part = {0, 6, 0, 0, 0};
    next.send(part);
    assert(client.readHoldingRegisters(0, 1).error().code == std::errc::timed_out && !client.isConnected());
    std::printf("client, late answers: ok\n");
}

void testTimeouts()
{
    const Raw listener = Raw::listen();
    auto client = newClient(listener.port());
    auto server = modbus::orThrow(modbus::Server::listen("127.0.0.1", 0));
    for (const auto t : {std::chrono::microseconds::min(), std::chrono::microseconds(-1), 0us, 1us, 999999us, 1000000us,
                         std::chrono::microseconds(INT_MAX * 1000LL), std::chrono::microseconds(INT_MAX * 1000LL + 1),
                         std::chrono::microseconds::max()}) {
        const bool inRange = t.count() >= 0 && t.count() <= INT_MAX * 1000LL; // fix 9
        assert(outcome(client.setResponseTimeout(t)).code == (inRange && t.count() != 0 ? 0 : EINVAL)); // 0: EINVAL in C
        assert(outcome(server.setReceiveTimeout(t)).code == (inRange ? 0 : EINVAL));
    }
    const auto now = [] { return std::chrono::steady_clock::now(); };
    assert(client.setResponseTimeout(1200ms) && client.connect()); // 1 s and 200000 us in C; without it 0.5 s
    auto start = now();
    assert(client.readCoils(0, 1).error().code == std::errc::timed_out);
    assert(now() - start > 1100ms);

    assert(server.setReceiveTimeout(100ms));
    const Raw silent = Raw::connect(server.port());
    assert(server.accept());
    start = now();
    assert(server.receive().error().code == std::errc::timed_out && !server.isConnected());
    assert(now() - start > 50ms);
    assert(server.receive().error().code == std::errc::not_connected);
    std::printf("timeouts: ok\n");
}

// ---- Server against a raw socket: every request goes to a server written in C and to the wrapper.

const modbus::Block blocks[4] = {{20, 20}, {5, 12}, {100, 10}, {0, 3}}; // coils, discrete inputs, holding, input registers

template <class Table>
void fill(Table&& t, unsigned seed, unsigned mod)
{
    for (auto& v : t)
        v = static_cast<std::remove_reference_t<decltype(v)>>((seed = seed * 7919 + 13) % mod & 0xFFFF);
}
template <class A, class B, class C, class D>
void fillAll(A&& coil, B&& discrete, C&& holding, D&& input)
{
    fill(coil, 1, 2);
    fill(discrete, 2, 2);
    fill(holding, 3, 65521);
    fill(input, 4, 65521);
}

struct Step { // one receive() and reply()
    Outcome receive, reply;
    Bytes request, answer;
    bool operator==(const Step& s) const
    {
        return receive == s.receive && reply == s.reply && request == s.request && answer == s.answer;
    }
};

struct Pair { // a server in C and the wrapper's
    ContextC c{0};
    int listener;
    int port;
    modbus_mapping_t* map;
    modbus::Server server = modbus::orThrow(modbus::Server::listen("127.0.0.1", 0));
    modbus::Mapping mapping = modbus::orThrow(modbus::Mapping::create(blocks[0], blocks[1], blocks[2], blocks[3]));

    Pair()
    {
        listener = modbus_tcp_pi_listen(c.c, 1);
        assert(listener >= 0);
        sockaddr_in a{};
        Length n = sizeof a;
        assert(getsockname(static_cast<RawSocket>(listener), reinterpret_cast<sockaddr*>(&a), &n) == 0);
        port = ntohs(a.sin_port);
        map = modbus_mapping_new_start_address(20, 20, 5, 12, 100, 10, 0, 3);
        assert(map);
        modbus_set_response_timeout(c.c, 0, 20000); // it sleeps that long after a wrong count
    }
    ~Pair()
    {
        modbus_mapping_free(map);
        closeRaw(static_cast<RawSocket>(listener));
    }

    std::vector<Step> runC(const Bytes& data)
    {
        using modbus::span;
        const auto t = [](auto* p, int n) { return span<std::remove_pointer_t<decltype(p)>>(p, static_cast<std::size_t>(n)); };
        fillAll(t(map->tab_bits, 20), t(map->tab_input_bits, 12), t(map->tab_registers, 10), t(map->tab_input_registers, 3));
        const Raw client = Raw::connect(port);
        client.send(data);
        client.endOfData();
        assert(modbus_tcp_pi_accept(c.c, &listener) >= 0);
        std::vector<Step> steps;
        for (;;) {
            Step s;
            std::uint8_t request[MODBUS_TCP_MAX_ADU_LENGTH];
            clearC();
            const int n = modbus_receive(c.c, request);
            if (n == -1) {
                s.receive = cError();
                steps.push_back(s);
                modbus_close(c.c);
                return steps;
            }
            s.request.assign(request, request + n);
            clearC();
            s.reply = cWrite(modbus_reply(c.c, request, n, map));
            assert(s.reply.code == 0);
            s.answer = client.readFrame();
            steps.push_back(s);
        }
    }

    std::vector<Step> runCpp(const Bytes& data)
    {
        fillAll(mapping.coils(), mapping.discreteInputs(), mapping.holdingRegisters(), mapping.inputRegisters());
        const Raw client = Raw::connect(server.port());
        client.send(data);
        client.endOfData();
        assert(server.accept() && server.isConnected());
        std::vector<Step> steps;
        for (;;) {
            Step s;
            staleErrors();
            const auto request = server.receive();
            if (!request) {
                s.receive = outcome(request.error());
                steps.push_back(s);
                assert(!server.isConnected());                                                 // fix 11
                assert(server.reply(mapping).error().code == std::errc::not_connected);        // not the old request
                assert(server.receive().error().code == std::errc::not_connected);
                return steps;
            }
            s.request.assign(request->begin(), request->end());
            staleErrors();
            s.reply = outcome(server.reply(mapping));
            s.answer = client.readFrame();
            assert(server.reply(mapping).error().code == modbus::errc::bad_data && server.isConnected()); // only once
            steps.push_back(s);
        }
    }

    void compare(const Bytes& data, const std::string& what)
    {
        const auto a = runC(data), b = runCpp(data);
        const auto same = [](auto s, const auto* p) { return std::equal(s.begin(), s.end(), p); };
        if (a != b || !same(mapping.coils(), map->tab_bits) || !same(mapping.discreteInputs(), map->tab_input_bits) ||
            !same(mapping.holdingRegisters(), map->tab_registers) || !same(mapping.inputRegisters(), map->tab_input_registers)) {
            std::fprintf(stderr, "server, %s: not the same as C (%zu and %zu steps)\n", what.c_str(), a.size(), b.size());
            std::abort();
        }
    }
};

void testRequests()
{
    const std::vector<Bytes> requests = {
        frame({1, 0, 20, 0, 20}),                                     // read all coils
        frame({2, 0, 6, 0, 9}),                                       // discrete inputs
        frame({3, 0, 100, 0, 10}),                                    // holding registers
        frame({4, 0, 0, 0, 3}),                                       // input registers
        frame({5, 0, 39, 0xFF, 0}),                                   // write a coil
        frame({6, 0, 109, 0x12, 0x34}),                               // write a register
        frame({15, 0, 21, 0, 10, 2, 0xCD, 0x03}),                     // write coils
        frame({16, 0, 108, 0, 2, 4, 1, 2, 3, 4}),                     // write registers
        frame({22, 0, 101, 0xF0, 0x0F, 0x12, 0x34}),                  // mask a register
        frame({23, 0, 100, 0, 3, 0, 101, 0, 2, 4, 9, 8, 7, 6}),       // write and read registers
        frame({17}),                                                  // report the unit
        frame({7}),                                                   // read the exception status
    };
    std::vector<std::pair<Bytes, std::string>> all = {{{}, "nothing"}, {Bytes(300, 0xFF), "300 x FF"}, {Bytes(300, 0), "300 x 0"}};
    for (const Bytes& r : requests) {
        const std::string name = "function " + std::to_string(r[7]);
        all.push_back({r, name});
        for (std::size_t n = 1; n < r.size(); ++n)
            all.push_back({Bytes(r.begin(), r.begin() + static_cast<std::ptrdiff_t>(n)), name + " cut to " + std::to_string(n)});
        for (std::size_t i = 0; i < r.size(); ++i)
            for (const int value : {r[i] ^ 1, r[i] ^ 0x80, r[i] - 1, 0, 0xFF}) {
                Bytes bad = r;
                bad[i] = static_cast<std::uint8_t>(value);
                if (bad != r)
                    all.push_back({bad, name + ", byte " + std::to_string(i) + " = " + std::to_string(bad[i])});
            }
        Bytes twice = r;
        twice.insert(twice.end(), requests[2].begin(), requests[2].end());
        all.push_back({twice, name + " and another request"});
    }
    // Many threads, because C sleeps 0.5 s after a wrong count; each has its own pair of servers.
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 32; ++t)
        threads.emplace_back([&] {
            Pair pair;
            for (std::size_t i; (i = next++) < all.size();)
                pair.compare(all[i].first, all[i].second);
        });
    for (std::thread& t : threads)
        t.join();
    std::printf("server, requests from a raw socket: same as C in %zu cases\n", all.size());
}

// ---- The wrapper's client and server together.

void testTogether(const char* host)
{
    auto listening = modbus::Server::listen(host, 0);
    if (!listening) { // no IPv6 here: C must say the same
        modbus_t* c = modbus_new_tcp_pi(host, "0");
        clearC();
        assert(modbus_tcp_pi_listen(c, 1) == -1 && cError() == outcome(listening.error()));
        modbus_free(c);
        std::printf("client and server on %s: skipped (%s)\n", host, listening.error().message.c_str());
        return;
    }
    modbus::Server server = std::move(*listening); // a move keeps the port
    assert(listening->port() == 0 && server.port() > 0);
    auto map = modbus::orThrow(modbus::Mapping::create({0, 2000}, {10, 2000}, {0, 65536}, {1000, 125}));
    map.discreteInputs()[1999] = 1;
    map.inputRegisters()[0] = 7;

    std::thread thread([&] {
        assert(server.accept());
        for (int i = 0; i < 2; ++i)
            assert(server.receive() && server.reply(map));
        for (;;) { // each time closes the connection with the client before
            assert(server.accept());
            while (server.receive() && server.reply(map)) {
            }
            if (map.coils()[1999] == 1) // the last thing the client does
                return;
        }
    });

    auto client = modbus::orThrow(modbus::Client::tcp(host, server.port()));
    assert(client.setResponseTimeout(30s) && client.connect());
    assert(client.writeRegister(65535, 0xBEEF));
    assert(client.readHoldingRegisters(65534, 2).value() == (std::vector<std::uint16_t>{0, 0xBEEF}));

    // The server has closed this connection: an error at once, no silent reconnecting, then connect() works.
    const auto lost = client.readHoldingRegisters(0, 1);
    assert(!lost && !client.isConnected());
    assert(lost.error().code == std::errc::connection_reset || lost.error().code == std::errc::connection_aborted ||
           lost.error().code == std::errc::broken_pipe);
    assert(client.readHoldingRegisters(0, 1).error().code == std::errc::not_connected);
    assert(client.connect());

    // The largest counts.
    std::vector<std::uint8_t> bits(1968);
    std::vector<std::uint16_t> regs(123);
    for (std::size_t i = 0; i < bits.size(); ++i)
        bits[i] = i % 3 == 0;
    for (std::size_t i = 0; i < regs.size(); ++i)
        regs[i] = static_cast<std::uint16_t>(i * 521);
    assert(client.writeCoils(32, bits));
    const auto back = client.readCoils(0, 2000);
    assert(back && back->size() == 2000 && std::equal(bits.begin(), bits.end(), back->begin() + 32));
    assert(client.writeRegisters(200, regs));
    const auto regsBack = client.readHoldingRegisters(200, 125);
    assert(regsBack && regsBack->size() == 125 && std::equal(regs.begin(), regs.end(), regsBack->begin()));
    regs.resize(121);
    const auto both = client.writeAndReadRegisters(201, regs, 200, 125); // writes first
    assert(both && both->size() == 125 && (*both)[0] == 0 && std::equal(regs.begin(), regs.end(), both->begin() + 1));
    const auto inputs = client.readDiscreteInputs(10, 2000);
    assert(inputs && inputs->size() == 2000 && inputs->back() == 1 && inputs->front() == 0);
    assert(client.readInputRegisters(1000, 125).value()[0] == 7);

    // What the mapping does not have is a Modbus exception, and the connection stays.
    assert(client.readCoils(1999, 2).error().code == modbus::errc::illegal_data_address);
    assert(client.readInputRegisters(999, 1).error().code == modbus::errc::illegal_data_address);
    assert(client.readHoldingRegisters(65535, 2).error().code == modbus::errc::illegal_data_address);
    assert(client.readDiscreteInputs(9, 1).error().code == modbus::errc::illegal_data_address);
    assert(client.isConnected());

    assert(client.writeCoil(1999, false) && client.writeCoil(1999, true));
    client.close();
    thread.join();
    std::printf("client and server on %s: ok\n", host);
}

void testMapping()
{
    using modbus::Block;
    using modbus::Mapping;
    for (const int n : {INT_MIN, -1, 0, 1, 65535, 65536, 65537, INT_MAX})
        for (int table = 0; table < 4; ++table) {
            int counts[4] = {0, 0, 0, 0};
            counts[table] = n;
            clearC();
            modbus_mapping_t* c = modbus_mapping_new(counts[0], counts[1], counts[2], counts[3]);
            const Outcome expected = c ? Outcome{} : cError();
            modbus_mapping_free(c);
            staleErrors();
            const auto m = Mapping::create({0, counts[0]}, {0, counts[1]}, {0, counts[2]}, {0, counts[3]});
            assert((m ? Outcome{} : outcome(m.error())) == expected && (expected.code == 0) == (n >= 0 && n <= 65536));
            if (m) {
                const std::size_t sizes[4] = {m->coils().size(), m->discreteInputs().size(), m->holdingRegisters().size(),
                                              m->inputRegisters().size()};
                for (int i = 0; i < 4; ++i)
                    assert(sizes[i] == static_cast<std::size_t>(counts[i]));
            }
            for (const Block b : {Block{-1, 1}, Block{INT_MIN, 1}, Block{65536, 1}, Block{1, 65536}, Block{INT_MAX, INT_MAX}}) { // fix 7
                Block t[4];
                t[table] = b;
                assert(Mapping::create(t[0], t[1], t[2], t[3]).error().code == std::errc::invalid_argument);
            }
        }
    auto m = modbus::orThrow(Mapping::create({}, {}, {65535, 1}, {}));
    m.holdingRegisters()[0] = 5;
    const auto values = m.holdingRegisters();
    Mapping moved = std::move(m);
    assert(values.data() == moved.holdingRegisters().data() && values[0] == 5);
    assert(m.coils().empty() && m.discreteInputs().empty() && m.holdingRegisters().empty() && m.inputRegisters().empty());

    // The server's calls out of order.
    auto server = modbus::orThrow(modbus::Server::listen("127.0.0.1", 0));
    assert(server.reply(moved).error().code == std::errc::not_connected);
    assert(server.receive().error().code == std::errc::not_connected);
    const Raw client = Raw::connect(server.port());
    assert(server.accept());
    assert(server.reply(moved).error().code == modbus::errc::bad_data && server.isConnected());
    assert(server.reply(m).error().code == std::errc::invalid_argument && server.isConnected()); // moved from
    client.send(frame({3, 0xFF, 0xFF, 0, 1}));
    const auto request = server.receive();
    assert(request);
    modbus::Server other = std::move(server); // the request and its frame move too
    assert((*request)[7] == 3 && other.reply(moved) && client.readFrame() == frame({3, 2, 0, 5}));
    assert(!server.isConnected() && server.port() == 0);
    for (const auto& r : {server.accept(), server.reply(moved), server.setReceiveTimeout(1s)})
        assert(r.error().code == std::errc::invalid_argument);
    assert(server.receive().error().code == std::errc::invalid_argument);

    // A server that is gone does not listen any more: bind() fails while anyone does.
    const int freed = modbus::orThrow(modbus::Server::listen("127.0.0.1", 0)).port();
    Raw::listen(false, freed);

    // A port in use: the same as C (on Windows C lets two programs have it).
    const std::string port = std::to_string(other.port());
    modbus_t* c = modbus_new_tcp_pi("127.0.0.1", port.c_str());
    clearC();
    const int s = modbus_tcp_pi_listen(c, 1);
    const Outcome expected = s == -1 ? cError() : Outcome{};
    if (s != -1)
        closeRaw(static_cast<RawSocket>(s));
    modbus_free(c);
    const auto second = modbus::Server::listen("127.0.0.1", other.port());
    assert((second ? Outcome{} : outcome(second.error())) == expected);
#ifdef _WIN32 // a port nobody may share: the reason must survive libmodbus closing its socket
    const Raw exclusive = Raw::listen(true);
    assert(modbus::Server::listen("127.0.0.1", exclusive.port()).error().code == std::errc::permission_denied);
#endif
    std::printf("mapping and server states: ok (port in use: %s)\n", second ? "allowed" : second.error().message.c_str());
}

// Without a serial port: arguments, and devices that cannot be opened.
void testRtu()
{
    struct Args {
        std::string device;
        int baud;
        char parity;
        int data, stop;
    };
    const auto compareNew = [](const Args& a) {
        clearC();
        modbus_t* c = modbus_new_rtu(a.device.c_str(), a.baud, a.parity, a.data, a.stop);
        const Outcome expected = c ? Outcome{} : cError();
        modbus_free(c);
        staleErrors();
        const auto client = modbus::Client::rtu(a.device, a.baud, static_cast<modbus::Parity>(a.parity), a.data, a.stop, 1);
        assert((client ? Outcome{} : outcome(client.error())) == expected);
        return expected.code;
    };
    std::fprintf(stderr, "(libmodbus now prints why it refuses serial port settings)\n");
    for (const char parity : {'N', 'E', 'O'})
        assert(compareNew({"x", 9600, parity, 8, 1}) == 0);
    for (const char parity : {'n', '\0', 'X'})
        assert(compareNew({"x", 9600, parity, 8, 1}) == EINVAL);
    for (const int baud : {INT_MIN, -1, 0, 1, INT_MAX})
        assert(compareNew({"x", baud, 'N', 8, 1}) == (baud > 0 ? 0 : EINVAL));
    for (const int data : {INT_MIN, 4, 5, 8, 9, INT_MAX})
        assert(compareNew({"x", 9600, 'N', data, 1}) == (data == 5 || data == 8 ? 0 : EINVAL));
    for (const int stop : {INT_MIN, 0, 1, 2, 3, INT_MAX})
        assert(compareNew({"x", 9600, 'N', 8, stop}) == (stop == 1 || stop == 2 ? 0 : EINVAL));
    assert(compareNew({"", 9600, 'N', 8, 1}) == EINVAL);
    using modbus::Client;
    using modbus::Parity;
    assert(Client::rtu(std::string("x\0y", 3), 9600, Parity::None, 8, 1, 1).error().code == std::errc::invalid_argument);
    for (const int unit : {-1, 248, 255}) // C asserts or sends 255 when the unit was never set
        assert(Client::rtu("x", 9600, Parity::None, 8, 1, unit).error().code == std::errc::invalid_argument);

#ifdef _WIN32
    const char* const devices[] = {"no such device", "NUL"};
#else
    const char* const devices[] = {"/no such device", "/dev/null"};
#endif
    for (const char* device : devices) {
        modbus_t* c = modbus_new_rtu(device, 9600, 'N', 8, 1);
        clearC();
        assert(modbus_connect(c) == -1);
        const Outcome expected = cError();
        modbus_free(c);
        auto client = modbus::orThrow(Client::rtu(device, 9600, Parity::None, 8, 1, 1));
        staleErrors();
        const auto r = client.connect();
        assert(outcome(r) == expected && expected.code != 0 && !client.isConnected());
        if (device == devices[0])
            assert(r.error().code == std::errc::no_such_file_or_directory);
        for (const Op& op : ops())
            assert(op.cpp(client).code == ENOTCONN);
        std::printf("serial port \"%s\": %s\n", device, r.error().message.c_str());
    }
}

// libmodbus opens `device` as a serial port, the test holds the other end: a pseudo-terminal, on Windows a named
// pipe (see rtu_pipe.c).
class Line {
public:
#ifdef _WIN32
    Line()
    {
        static int number = 0;
        device = "\\\\.\\pipe\\modbus_test-" + std::to_string(GetCurrentProcessId()) + '-' + std::to_string(++number);
        end_ = CreateNamedPipeA(device.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE, 1, 4096, 4096, 0, nullptr);
        assert(end_ != INVALID_HANDLE_VALUE);
    }
    void unplug() { assert(CloseHandle(std::exchange(end_, nullptr))); }
    void send(const Bytes& b) const
    {
        DWORD n;
        assert(WriteFile(end_, b.data(), static_cast<DWORD>(b.size()), &n, nullptr) && n == b.size());
    }
#else
    Line() : end_(posix_openpt(O_RDWR | O_NOCTTY))
    {
        assert(end_ >= 0 && grantpt(end_) == 0 && unlockpt(end_) == 0);
        device = ptsname(end_);
    }
    void unplug() { assert(::close(std::exchange(end_, 0)) == 0); }
    void send(const Bytes& b) const { assert(::write(end_, b.data(), b.size()) == static_cast<ssize_t>(b.size())); }
#endif
    ~Line()
    {
        if (end_)
            unplug();
    }
    Line(const Line&) = delete;

    // n bytes; on POSIX fewer when nothing comes for 5 s.
    Bytes read(std::size_t n) const
    {
        Bytes b(n);
        std::size_t have = 0;
        while (have < n) {
#ifdef _WIN32
            DWORD got;
            assert(ReadFile(end_, b.data() + have, static_cast<DWORD>(n - have), &got, nullptr));
#else
            pollfd p{end_, POLLIN, 0};
            if (poll(&p, 1, 5000) == 0)
                break;
            const auto got = ::read(end_, b.data() + have, n - have);
            assert(got > 0);
#endif
            have += static_cast<std::size_t>(got);
        }
        b.resize(have);
        return b;
    }
    std::string device;

private:
#ifdef _WIN32
    HANDLE end_;
#else
    int end_;
#endif
};

Bytes rtu(Bytes b) // adds the CRC, the low byte first
{
    unsigned crc = 0xFFFF;
    for (const std::uint8_t byte : b) {
        crc ^= byte;
        for (int i = 0; i < 8; ++i)
            crc = crc & 1 ? crc >> 1 ^ 0xA001 : crc >> 1;
    }
    b.push_back(static_cast<std::uint8_t>(crc));
    b.push_back(static_cast<std::uint8_t>(crc >> 8));
    return b;
}

void testRtuExchange()
{
    const Bytes request = rtu({17, 3, 0, 5, 0, 2}), good = rtu({17, 3, 4, 0x12, 0x34, 0xFF, 0xFE});
    Bytes badCrc = good, tooMuch = good;
    badCrc.back() ^= 1;
    tooMuch.insert(tooMuch.end(), 40, 0xEE);
    const std::pair<Bytes, int> answers[] = {
        {good, 0},
        {badCrc, EMBBADCRC},
        {rtu({18, 3, 4, 0x12, 0x34, 0xFF, 0xFE}), EMBBADSLAVE},
        {rtu({17, 3, 2, 0x12, 0x34}), EMBBADDATA},
        {rtu({17, 4, 4, 0x12, 0x34, 0xFF, 0xFE}), EMBBADDATA},
        {Bytes(good.begin(), good.end() - 3), ETIMEDOUT},
        {rtu({17, 0x83, 2}), EMBXILADD},
        {rtu({17, 0x84, 2}), EMBBADEXC},
        {tooMuch, 0},
    };
    Line c, cpp;
    modbus_t* raw = modbus_new_rtu(c.device.c_str(), 19200, 'E', 8, 1);
    assert(raw && modbus_set_slave(raw, 17) == 0);

    auto client = modbus::orThrow(modbus::Client::rtu(cpp.device, 19200, modbus::Parity::Even, 8, 1, 17));
#ifdef _WIN32
    assert(client.connect());
    assert(modbus_connect(raw) == 0 && modbus_set_socket(raw, 0) == 0); // C needs what Client::connect() does
#else
    const auto nextDescriptor = [] {
        const int n = dup(0);
        ::close(n);
        return n;
    };
    const int before = nextDescriptor();
    assert(client.connect() && client.connect() && client.connect());
    assert(nextDescriptor() == before + 1); // fix 6: C would leave two ports open
    assert(modbus_connect(raw) == 0);
#endif

    const auto answering = [&](const Line& line, const Bytes& answer, const auto& call) {
        std::thread device([&] {
            assert(line.read(8) == request);
            line.send(answer);
        });
        const Outcome o = call();
        device.join();
        return o;
    };
    const auto read = [&] { return outcome(client.readHoldingRegisters(5, 2)); };
    for (const auto& [answer, code] : answers) {
        modbus_flush(raw); // C keeps what is left of the last answer
        const Outcome expected = answering(c, answer, [&] { return cRead(raw, modbus_read_registers, 5, 2); });
        assert(expected.code == code);
        const Outcome got = answering(cpp, answer, read);
        if (!(got == expected))
            mismatch("RTU answer", expected, got);
        assert(client.isConnected()); // the port stays open, and what is left does not spoil the next answer
        assert(answering(cpp, good, read) == (Outcome{0, "", {0x1234, 0xFFFE}}));
    }

    // Fix 12: an answer that is there before the request belongs to an earlier one.
    modbus_flush(raw);
    c.send(good);
    assert(cRead(raw, modbus_read_registers, 5, 2).code == 0);
    cpp.send(good);
    std::this_thread::sleep_for(std::chrono::milliseconds(100)); // until the terminal has passed it on
    assert(read().code == ETIMEDOUT);
    assert(cpp.read(8) == request);

    assert(client.setUnit(0)); // a broadcast: sent, and nobody answers
    assert(client.writeRegister(1, 2).error().code == std::errc::timed_out);
    assert(cpp.read(8) == rtu({0, 6, 0, 1, 0, 2}));

#ifndef _WIN32
    // Throwing away the input leaves alone what is still being sent. A pseudo-terminal keeps about 4 KB for its
    // reader; what comes after that waits, as in a slow port.
    const std::vector<std::uint16_t> many(MODBUS_MAX_WRITE_REGISTERS, 0x5555);
    assert(client.setResponseTimeout(1ms));
    for (int i = 0; i < 20; ++i)
        assert(client.writeRegisters(0, many).error().code == std::errc::timed_out);
    Bytes one = {0, 16, 0, 0, 0, 123, 246}, all;
    one.resize(7 + 246, 0x55);
    one = rtu(one);
    for (int i = 0; i < 20; ++i)
        all.insert(all.end(), one.begin(), one.end());
    assert(cpp.read(all.size()) == all);
#endif

    // Fix 1: the port itself fails, and is closed, so that a loop with isConnected() opens it again.
    c.unplug();
    cpp.unplug();
    const Outcome gone = cRead(raw, modbus_read_registers, 5, 2);
    assert(gone.code != 0 && gone.code != ETIMEDOUT && gone.category != "modbus");
    assert(read() == gone && !client.isConnected());
    assert(!client.connect());
    modbus_close(raw);
    modbus_free(raw);
    std::printf("RTU over a simulated port: ok (unplugged: %s %d)\n", gone.category.c_str(), gone.code);
}

void testErrors()
{
    using modbus::errc;
    for (int code = MODBUS_ENOBASE - 2; code <= EMBBADSLAVE + 2; ++code) {
        const std::error_code e(code, modbus::category());
        const std::string cText = modbus_strerror(code);
        const bool noText = code <= MODBUS_ENOBASE || code == MODBUS_ENOBASE + 9 || code == EMBUNKEXC || code > EMBBADSLAVE;
        assert(e.message() == (noText ? "Unknown Modbus error" : cText)); // fix 8
        assert(noText == (cText.find("nknown error") != std::string::npos));
    }
    assert(std::string(modbus::category().name()) == "modbus");
    assert(std::error_code(errc::gateway_target).value() == EMBXGTAR && std::error_code(errc::bad_slave).value() == EMBBADSLAVE);

#ifdef _WIN32 // the same std::errc with every compiler; others stay in std::system_category()
    for (const auto& [from, to] : winsock) {
        clearC();
        WSASetLastError(from);
        assert(modbus::detail::lastError() == std::make_error_code(to));
    }
    WSASetLastError(ERROR_FILE_NOT_FOUND);
    assert(modbus::detail::lastError() == std::error_code(ERROR_FILE_NOT_FOUND, std::system_category()));
#endif
    clearC(); // C failed and did not say why
    assert(modbus::detail::lastError() == std::errc::io_error);

    assert(modbus::orThrow(modbus::Result<int>(5)) == 5);
    modbus::orThrow(modbus::Result<void>());
    try {
        modbus::orThrow(modbus::Client::tcp("127.0.0.1", 502, 248));
        assert(false);
    } catch (const std::system_error& e) {
        assert(e.code() == std::errc::invalid_argument && e.what() == std::system_error(e.code()).what() + std::string());
    }
    std::printf("errors: ok\n");
}

} // namespace

int main()
{
#ifdef _MSC_VER // a failed assert prints and exits instead of opening a dialog
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
#endif
    std::setvbuf(stdout, nullptr, _IONBF, 0);
#ifdef _WIN32
    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0); // for the test's own sockets; libmodbus does it for its own
#endif

    testErrors();
    testRtu();
    testRtuExchange();
    testMapping();
    testStates();
    testLists();
    testArguments();
    testAnswers();
    testLateAnswer();
    testTimeouts();
    testRequests();
    testTogether("127.0.0.1");
    testTogether("::1");
    std::printf("all tests passed\n");
}
