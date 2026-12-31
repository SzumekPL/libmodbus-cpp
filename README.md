<p align="center">
  <img width="694" src="docs/logo.svg" alt="libmodbus-cpp: modbus for modern C++">
</p>

<p align="center">
  <img src="https://img.shields.io/badge/C%2B%2B-17%20%7C%2023-facc15?style=flat-square" alt="C++17 and C++23">
  <img src="https://img.shields.io/badge/libmodbus-3.2.0-fb923c?style=flat-square" alt="libmodbus 3.2.0">
  <img src="https://img.shields.io/badge/wrapper-one%20header-0ea5e9?style=flat-square" alt="the wrapper is one header">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3fb950?style=flat-square" alt="MIT license"></a>
</p>

<p align="center">
  <a href="#-quick-start">Quick start</a> ·
  <a href="#-api">API</a> ·
  <a href="#-errors">Errors</a> ·
  <a href="#-differences-from-the-c-api">Differences from C</a>
</p>

<h1></h1>

<img align="right" width="50%" src="docs/typed.svg" alt="The same job: 20 lines in C, 6 with libmodbus-cpp">

**The libmodbus you know, without the pain of C.**

A small C++17/C++23 wrapper for [libmodbus](https://libmodbus.org/) 3.2.0, the C library for the Modbus protocol: a client over TCP and over a serial port (RTU), and a simple TCP server for one client at a time.

- **Easy:** registers come as a `std::vector<std::uint16_t>`.
- **Safe:** connections close themselves, and a late answer never goes to the next question over TCP.
- **Clear:** errors are values (`std::expected`), or exceptions with `modbus::orThrow`.
- **Small:** one header, C++17 or C++23.
- **Tested:** 2542 answers and 863 questions compared with the C library.

<br clear="right">

## 🚀 Quick start

### Step 1. Add it to your project

<details>
<summary><b>As a subfolder</b></summary>
<br>

```cmake
add_subdirectory(libmodbus-cpp)
target_link_libraries(my_app PRIVATE libmodbus_cpp::libmodbus_cpp)
```

</details>

<details>
<summary><b>As an installed package</b></summary>
<br>

First `cmake --install build --prefix <folder>`, then:

```cmake
find_package(libmodbus_cpp CONFIG REQUIRED) # with -DCMAKE_PREFIX_PATH=<folder>
target_link_libraries(my_app PRIVATE libmodbus_cpp::libmodbus_cpp)
```

The wrapper is `modbus.hpp`, the C header is `modbus.h`. The install puts `modbus.h`, the library and the two C++17 headers in `libmodbus_cpp` subfolders, so it does not overwrite the files of a system libmodbus, and the target sets the paths itself. On MSVC the target also defines `DLLBUILD`. Without it `modbus.h` looks for a DLL.

</details>

### Step 2. Use it

```cpp
#include <modbus.hpp>
#include <cstdio>

int main()
{
    auto client = modbus::Client::tcp("192.168.1.10"); // port 502
    if (!client) {
        std::fprintf(stderr, "%s\n", client.error().message.c_str());
        return 1;
    }
    if (const auto r = client->connect(); !r) {
        std::fprintf(stderr, "connect: %s\n", r.error().message.c_str());
        return 1;
    }
    const auto registers = client->readHoldingRegisters(100, 4); // addresses 100..103
    if (!registers) {
        std::fprintf(stderr, "read: %s\n", registers.error().message.c_str()); // e.g. "Illegal data address"
        return 1;
    }
    for (const std::uint16_t value : *registers)
        std::printf("%u\n", static_cast<unsigned>(value));
}
```

A serial port, one read every second, here with exceptions for the setup (`modbus::orThrow` throws `std::system_error`):

```cpp
auto client = modbus::orThrow(modbus::Client::rtu("COM3", 19200, modbus::Parity::Even, 8, 1, 17)); // device number 17
modbus::orThrow(client.setResponseTimeout(std::chrono::seconds(1)));
for (;; std::this_thread::sleep_for(std::chrono::seconds(1))) {
    if (!client.isConnected() && !client.connect())
        continue;
    if (const auto r = client.readInputRegisters(0, 2))
        std::printf("%u %u\n", static_cast<unsigned>((*r)[0]), static_cast<unsigned>((*r)[1]));
    else
        std::fprintf(stderr, "%s\n", r.error().message.c_str());
}
```

A server:

```cpp
// {first address, count}: 16 coils from 0, no discrete inputs, 10 registers from 100, no input registers
auto mapping = modbus::orThrow(modbus::Mapping::create({0, 16}, {}, {100, 10}, {}));
mapping.holdingRegisters()[0] = 1234; // address 100

auto server = modbus::orThrow(modbus::Server::listen("127.0.0.1", 1502));
modbus::orThrow(server.setReceiveTimeout(std::chrono::seconds(30))); // a silent client does not block the server
for (;;) {
    if (!server.accept())
        continue;
    while (server.receive() && server.reply(mapping)) {
        // here you can look at mapping.coils() and change values before the next question
    }
}
```

## 📖 API

| Call | What it does |
|---|---|
| `modbus::Client::tcp(host, port = 502, unit = 255)` | Creates a TCP client (`modbus_new_tcp_pi`); `host` is a name or an IPv4 or IPv6 address. |
| `modbus::Client::rtu(device, baud, parity, dataBits, stopBits, unit)` | Creates a client on a serial port (`modbus_new_rtu`). |
| `connect()`, `close()`, `isConnected()` | Connects (it first closes an open connection), closes, says if there is a connection. |
| `setUnit(unit)`, `setResponseTimeout(t)` | The number of the device; how long to wait for an answer (0.5 s at the start). |
| `readCoils`, `readDiscreteInputs` `(addr, count)` | 1–2000 bits as `std::vector<std::uint8_t>`, each one is 0 or 1. |
| `readHoldingRegisters`, `readInputRegisters` `(addr, count)` | 1–125 registers as `std::vector<std::uint16_t>`. |
| `writeCoil(addr, on)`, `writeRegister(addr, value)` | Writes one value. |
| `writeCoils(addr, values)`, `writeRegisters(addr, values)` | Writes 1–1968 bits (0 is off, the rest on) or 1–123 registers. |
| `writeAndReadRegisters(writeAddr, values, readAddr, readCount)` | In one question, writes 1–121 registers and reads 1–125 registers; the write comes first. |
| `modbus::Server::listen(host, port = 502)` | Starts listening; port 0 chooses a free one, and `port()` tells you which. |
| `Server::accept()`, `receive()`, `reply(mapping)` | Waits for a client; waits for a question and returns its frame; does it on `mapping` and answers. |
| `Server::setReceiveTimeout(t)` | How long `receive` waits for a question; 0, as at the start, is without a limit. |
| `modbus::Mapping::create(coils, discreteInputs, holdingRegisters, inputRegisters)` | The tables of a server, each one as `modbus::Block{start, count}`. |
| `Mapping::coils()`, `discreteInputs()`, `holdingRegisters()`, `inputRegisters()` | The values as a `modbus::span`; element 0 has the address `start`. |
| `modbus::Result<T>` | `modbus::expected<T, modbus::Error>` |
| `modbus::expected`, `modbus::span` | `std::expected` and `std::span` when the standard library has them (C++23, C++20); in C++17 `tl::expected` and `nonstd::span` (span-lite) with almost the same interface. |
| `modbus::orThrow(result)` | Returns the value or throws `std::system_error` with the same code. |

<details>
<summary><b>Good to know: addresses, units, times, threads</b></summary>
<br>

- **Addresses are the same as in the frame, from 0.** "Register 40001" from the documentation of a device is `readHoldingRegisters(0, …)`.
- `unit` is 0–247, and over TCP also 255 (the server itself, not a device behind a gateway). 0 means all devices: on a serial port nobody answers then, so the write is sent, but it returns `timed_out`. Then set a `setResponseTimeout` longer than the sending: 123 registers at 4800 baud take almost 0.6 s. If not, the next question goes out without the break by which devices recognize the end of a frame.
- Times are `std::chrono`, up to 24 days.
- You can move `Client`, `Server` and `Mapping`, but you cannot copy them. An object after a move returns `invalid_argument`.
- Do not use one object from two threads at the same time. `reply` reads and writes the `Mapping`, so do not touch it from another thread during this time.
- Keep only 0 and 1 in the bit tables. C mixes any other value into the neighboring bits of the answer.
- Read `float` numbers in two registers with the C functions, e.g. `modbus_get_float_abcd(registers->data())`.

</details>

## 🔌 Lost connections and wrong answers

- **Over TCP a failed read or write closes the connection**, unless the device answered with a Modbus exception or nothing was sent (a wrong argument). A late or cut answer could break the next calls. Later calls return `not_connected` until you call `connect()`. The wrapper never connects by itself.
- **A serial port stays open** after a wrong answer and after `timed_out`. Only another system error closes it, e.g. after you unplug a USB adapter; then call `connect()`, as over TCP.
- RTU has no transaction numbers, so before each question the wrapper throws away what came earlier. An answer that comes only after the next question can still look like the answer to it: set a `setResponseTimeout` longer than the slowest answer of the device.
- After a write error other than a Modbus exception it is not known if the device did it.
- You cannot get data from a failed call: the result is either all values or an error.
- **The mode `modbus_set_error_recovery` is never on.** With `MODBUS_ERROR_RECOVERY_LINK` C repeats the sending without end, so a call may never return.
- After every error of `receive` and `reply` the server closes the connection with the client. Then call `accept()`. The exceptions are `reply` without a question (`bad_data`) and with a moved `Mapping` (`invalid_argument`): the connection stays.

## 🔒 Security

Modbus has no passwords and no encryption: who can connect to a server can write to it. That is why `listen` needs an address. `"127.0.0.1"` lets in only this computer, `"0.0.0.0"` and `"::"` let in everybody from the network.

The server handles one client at a time. A client that connects and says nothing blocks the others until you set `setReceiveTimeout`. A client that sends questions and does not read the answers, or sends one byte at a time, can still keep it busy.

In a TCP answer libmodbus does not check the device number or the length from the header, and the server answers to every number (it is in `(*request)[6]`). It checks the rest: the transaction and protocol numbers, the function, the length, the number of values, and for a write also the address.

## 🚨 Errors

`result.error()` is `modbus::Error { std::error_code code; std::string message; }`. libmodbus codes (over `MODBUS_ENOBASE`) have the category `modbus::category()` with the name `"modbus"` and names in `modbus::errc`: `e.code == modbus::errc::illegal_data_address`. Compare system errors with `std::errc`: `e.code == std::errc::timed_out`, also on Windows, where the wrapper translates the Winsock codes. Errors of a serial port on Windows have `std::system_category()`. `message` is `code.message()`.

| Code | When |
|---|---|
| `errc::illegal_function`, `illegal_data_address`, `illegal_data_value`, `server_failure`, `acknowledge`, `server_busy`, `negative_acknowledge`, `memory_parity`, `gateway_path`, `gateway_target` | the device answered with a Modbus exception |
| `errc::illegal_data_value` | also: a number of values over the limit; nothing was sent |
| `errc::illegal_data_address` | also: an address outside 0–65535; nothing was sent |
| `errc::bad_data`, `bad_exception` | the answer does not match the question; in a server: a broken question or a `reply` without a question |
| `errc::bad_crc`, `bad_slave` | only RTU: a wrong checksum, an answer of another device |
| `std::errc::timed_out` | no answer in time, or a silence longer than 0.5 s in the middle of it |
| `std::errc::connection_reset`, `connection_aborted`, `broken_pipe` | the other side closed the connection |
| `std::errc::connection_refused` | nobody listens; also an unknown host name, as in C |
| `std::errc::not_connected` | before `connect()` or `accept()`, after `close()`, after an error that closed the connection |
| `std::errc::invalid_argument` | a wrong argument; `writeAndReadRegisters` with a count below 1; an object after a move |

A device can also send an exception with a number that Modbus does not know. `bad_exception` means a number over 11, and 0 and 9 have the value `MODBUS_ENOBASE + number` and the text `Unknown Modbus error`.

## 🔍 Differences from the C API

The wrapper does exactly the same as the C API. The test checks this mostly on bad data: a C client and the wrapper get the same 2542 answers from a raw socket (1589 of them end with an error), and a C server and the wrapper get the same 863 questions. There are frames cut in every place, with every byte changed, too long, with an answer to another question, with every exception number. The test compares the error code with its category, the data, the bytes of questions and answers, and the tables of the server. The differences below are there on purpose. They are fixes:

<details>
<summary><b>Show all 12 differences</b></summary>
<br>

1. **An error over TCP closes the connection.** In C after one late answer each next call gets the answer to the previous one, so `EMBBADDATA` without end. Only a system error other than `timed_out` closes a serial port.
2. **Before `connect()` you get `not_connected`**, checked before the arguments. C sends to the socket -1: on Linux this gives `EBADF`, and on Windows `errno` stays from an earlier error.
3. **An address outside 0–65535** is `illegal_data_address`. C sends the lower 16 bits, so it reads or writes another place.
4. **An empty `modbus::span`** gives the same error as any count of 0, also with `data() == nullptr` (in C `EINVAL`).
5. **More than `INT_MAX` values** is `illegal_data_value`, not a small number after wrapping around.
6. **`connect()` first closes an open connection.** C leaves the old one when the new one fails, and an open serial port leaks.
7. **A table that does not fit in 0–65535** is `invalid_argument`. C checks only its length.
8. **Codes without a text in C** have their own text instead of `strerror`, which is not safe in many threads everywhere.
9. **A time over 24 days** is `invalid_argument`: on Windows the calculation in C would overflow.
10. **An empty `host`** is `invalid_argument`. In C it means this computer for a client on Windows, and every address for a server.
11. **The server closes the connection** after an error and before the next `accept()`. In C the previous socket leaks.
12. **RTU throws away what came before the question.** C would take a late answer for the right one.

</details>

## 🪟 Fixes for libmodbus on Windows

The source of libmodbus is not changed, but `config.h`, which must be generated anyway, works around two bugs of version 3.2.0:

- **Without this no TCP connection opens on Windows.** libmodbus rejects sockets with a number from `FD_SETSIZE` (64) up, and on Windows a socket is a handle, usually with a bigger value. `modbus_connect` then returns `EINVAL`.
- The reason of an error is lost, because `closesocket()` sets `WSAGetLastError()` to zero. You would get "input/output error" in place of "port in use".

`connect()` works around a third bug: **without this RTU on Windows gets no answer at all.** libmodbus checks a socket number, which a serial port on Windows does not have, and returns `EINVAL` after it sends the question.

## 🔧 For developers

<details>
<summary><b>Build and test</b></summary>
<br>

You need CMake 3.24 or newer and a compiler with C++17 or newer. CMake downloads libmodbus with FetchContent (git, the release tag from the first `GIT_TAG` in `CMakeLists.txt`). libmodbus has only autotools, so `CMakeLists.txt` builds a static library `modbus` from the same `.c` files, and generates `config.h` and `modbus-version.h` itself: it checks in the system what `configure.ac` checks. It also downloads two headers that replace missing types in C++17: [tl::expected](https://github.com/TartanLlama/expected) v1.3.1 and [span-lite](https://github.com/martinmoene/span-lite) v0.11.0. C++23 does not use them.

```powershell
cmake -S . -B build -G "Visual Studio 17 2022" -A x64
```

```powershell
cmake --build build --config Release
```

```powershell
ctest --test-dir build -C Release --output-on-failure
```

The test uses only the addresses 127.0.0.1 and ::1 and free ports from the system. **A real serial port is not tested.** The RTU exchange is compared with C on a simulated port. On Linux it is a pseudoterminal, and on Windows a named pipe: there `test/rtu_pipe.c` replaces the system functions that a pipe does not support (`SetCommState` and similar).

</details>

<details>
<summary><b>CI</b></summary>
<br>

- **CI** (`.github/workflows/ci.yml`) builds the project and runs the tests on every push to `main` and every PR: GCC and Clang on Ubuntu, MSVC on Windows, in Debug and Release (C++23), GCC in C++17, and GCC with ASan and UBSan (leaks, double free, access outside a buffer, undefined behavior). After the tests it installs the package and builds `test/consumer` with `find_package`, like another project would.
- **Upstream** (`.github/workflows/upstream.yml`) checks every Monday if there is a newer libmodbus release tag. If yes, it updates the first `GIT_TAG`, builds, runs the tests and opens an issue `Upstream <tag>: tests passed/failed` with the result and a ready change for `CMakeLists.txt` (one issue for each release). You can also start it by hand (Actions → Upstream → Run workflow).

</details>

## 🚧 Limits

- Not supported: raw questions, `modbus_report_slave_id`, `modbus_mask_write_register`, passing questions on (`modbus_proxy`), RS-485 with line control, a server on a serial port, many clients at the same time, answering with your own exception, and a time limit for `accept`.
- On Windows a refused IPv4 connection is `timed_out` after the time from `setResponseTimeout`, because C does not see the refusal there. With an IPv6 address `connect` waits as long as the system decides (about 2 s when refused). `localhost` is usually both addresses, one after another.
- On Windows a port used by another libmodbus server is not an error: C sets `SO_REUSEADDR`, which there lets two programs share a port.
- Give ports from `COM10` up as `\\.\COM10` (in C++ `"\\\\.\\COM10"`).
- With wrong settings of a serial port, C prints the reason to stderr.
- `modbus.h` defines the macros `ON`, `OFF`, `TRUE` and `FALSE`, and on Windows it includes `<winsock2.h>`. Before it, `modbus.hpp` defines `NOMINMAX` (if it is not defined). You can include `<windows.h>` earlier, also without `WIN32_LEAN_AND_MEAN`.
- The results are normal `std::vector`: when there is no memory, you get `std::bad_alloc`.

## 📄 License

**libmodbus uses the LGPL 2.1 or newer and is linked statically here**, so its code goes into your program. As long as you do not give the program to anybody, this changes nothing. When you distribute it, also in a closed product, the LGPL requires that the person who gets it can replace libmodbus with their own version and link the program again. In practice:

- add the text of the license (the install puts `COPYING.LESSER` in `share/doc/libmodbus_cpp`) and a note that the program uses libmodbus,
- make the source of libmodbus available, in the version you use,
- make the object files (`.obj`, `.o`) or the source of your program available, enough to link it again,
- do not forbid changing the program for the own use of the person who gets it, or the reverse engineering needed to debug such changes.

If you cannot give the object files, link libmodbus dynamically; this project does not build such a variant. This is a description, not legal advice: the text of the license decides.

The wrapper itself uses the MIT license (file `LICENSE`). The two C++17 headers installed with the package have their own licenses: tl::expected CC0, span-lite Boost Software License 1.0.

---

🤖 AI model used: Claude Opus 5.6 eXtra
