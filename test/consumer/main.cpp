#ifdef _WIN32
#include <windows.h> // on purpose without NOMINMAX and WIN32_LEAN_AND_MEAN: neither min/max nor winsock.h may break modbus.hpp
#endif
#include <modbus.hpp>

int main()
{
    auto server = modbus::Server::listen("127.0.0.1", 0); // links the sockets, needs no running client
    if (!server || server->port() == 0)
        return 1;
    auto client = modbus::Client::tcp("127.0.0.1", server->port());
    if (!client || !client->connect())
        return 2;
    const auto r = client->readHoldingRegisters(0, 126); // over the limit: C refuses it without sending
    return !r && r.error().code == modbus::errc::illegal_data_value ? 0 : 3;
}
