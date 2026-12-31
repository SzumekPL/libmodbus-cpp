// Only has to compile: modbus.hpp after <windows.h>, which includes winsock.h unless _WINSOCKAPI_ is defined.
// CMakeLists.txt compiles this file both ways.
#include <windows.h>

#include <modbus.hpp>
