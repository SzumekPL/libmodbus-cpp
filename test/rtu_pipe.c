/* Windows only: libmodbus's modbus-rtu.c with a named pipe in place of a serial port, for testRtuExchange().
   Only the calls that a pipe refuses are replaced. The linker takes this file instead of the same one in the library. */
#define _CRT_SECURE_NO_WARNINGS
#include <config.h>
#include <windows.h>

static DWORD timeout;

static BOOL getState(HANDLE h, DCB* d) { return GetFileType(h) == FILE_TYPE_PIPE || GetCommState(h, d); }
static BOOL setState(HANDLE h, DCB* d)
{
    (void)h;
    (void)d;
    return TRUE;
}
static BOOL setTimeouts(HANDLE h, COMMTIMEOUTS* t)
{
    (void)h;
    timeout = t->ReadTotalTimeoutConstant;
    return TRUE;
}
/* As a serial port: waits for all `size` bytes, after the timeout gives what there is. */
static BOOL readPort(HANDLE h, void* buffer, DWORD size, DWORD* got, void* overlapped)
{
    const ULONGLONG start = GetTickCount64();
    DWORD ready = 0;
    *got = 0;
    for (;;) {
        if (!PeekNamedPipe(h, NULL, 0, NULL, &ready, NULL))
            return FALSE;
        if (ready >= size || GetTickCount64() - start >= timeout)
            return ready == 0 || ReadFile(h, buffer, ready < size ? ready : size, got, overlapped);
        Sleep(1);
    }
}
static BOOL purge(HANDLE h, DWORD what)
{
    char buffer[512];
    DWORD ready;
    (void)what;
    while (PeekNamedPipe(h, NULL, 0, NULL, &ready, NULL) && ready > 0)
        ReadFile(h, buffer, sizeof buffer, &ready, NULL);
    return TRUE;
}

#define GetCommState getState
#define SetCommState setState
#define SetCommTimeouts setTimeouts
#define ReadFile readPort
#define PurgeComm purge
#include "modbus-rtu.c"
