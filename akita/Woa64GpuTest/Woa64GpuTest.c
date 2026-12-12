/*
 * Woa64GpuTest: a user-mode client of \\.\Woa64Gpu, for test images. A service of its own process (LocalSystem,
 * started at boot by the service control manager): it waits for the kept GPU, asks for its INFO, runs the driver's
 * small compute shader a few times through IOCTL_W64GPU_COMPUTE and writes what came back to
 * C:\Data\Users\Public\Documents\Woa64Gpu.log (Device Portal's file API reads it from PublicDocuments). Then it stops.
 *
 * No C runtime: ntdll for files and the device, the service API for the three calls a service must make.
 *
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 */
#include <windows.h>
#include <winternl.h>
#include <winioctl.h>
#include "..\Woa64Gpu\w64gpu.h"

NTSYSAPI NTSTATUS NTAPI NtWriteFile(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK, PVOID, ULONG, PLARGE_INTEGER, PULONG);
NTSYSAPI NTSTATUS NTAPI NtDelayExecution(BOOLEAN, PLARGE_INTEGER);
NTSYSAPI NTSTATUS NTAPI NtTerminateProcess(HANDLE, NTSTATUS);

#pragma function(memset)
void *memset(void *Dst, int Value, size_t Count)
{
    unsigned char *D = (unsigned char *)Dst;

    while (Count--) {
        *D++ = (unsigned char)Value;
    }
    return Dst;
}

static SERVICE_STATUS_HANDLE gService;
static HANDLE gLog;
static WCHAR gName[] = L"Woa64GpuTest";

static HANDLE Open(const WCHAR *Path, ACCESS_MASK Access, ULONG Disposition, NTSTATUS *Status)
{
    UNICODE_STRING Name;
    OBJECT_ATTRIBUTES Oa;
    IO_STATUS_BLOCK Io;
    HANDLE File = NULL;

    RtlInitUnicodeString(&Name, Path);
    InitializeObjectAttributes(&Oa, &Name, OBJ_CASE_INSENSITIVE, NULL, NULL);
    *Status = NtCreateFile(&File, Access | SYNCHRONIZE, &Oa, &Io, NULL, FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ,
                           Disposition, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE, NULL, 0);
    return NT_SUCCESS(*Status) ? File : NULL;
}

/* a line: the text, then each value in hexadecimal */
static void Say(const char *Text, ULONG Count, const ULONG64 *Values)
{
    char Line[200];
    ULONG N = 0, i;
    int Shift;
    IO_STATUS_BLOCK Io;

    if (gLog == NULL) {
        return;
    }
    while (*Text != 0 && N < 100) {
        Line[N++] = *Text++;
    }
    for (i = 0; i < Count && N < sizeof(Line) - 20; i++) {
        Line[N++] = ' ';
        for (Shift = 60; Shift > 0 && ((Values[i] >> Shift) & 15) == 0; Shift -= 4) {
        }
        for (; Shift >= 0; Shift -= 4) {
            Line[N++] = "0123456789abcdef"[(Values[i] >> Shift) & 15];
        }
    }
    Line[N++] = '\r';
    Line[N++] = '\n';
    (void)NtWriteFile(gLog, NULL, NULL, NULL, &Io, Line, N, NULL, NULL);
}

static void SleepMs(ULONG Ms)
{
    LARGE_INTEGER T;

    T.QuadPart = -10000LL * Ms;
    (void)NtDelayExecution(FALSE, &T);
}

static void Report(DWORD State)
{
    SERVICE_STATUS S;

    memset(&S, 0, sizeof(S));
    S.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    S.dwCurrentState = State;
    (void)SetServiceStatus(gService, &S);
}

static DWORD WINAPI Control(DWORD Code, DWORD Type, LPVOID Data, LPVOID Context)
{
    UNREFERENCED_PARAMETER(Type);
    UNREFERENCED_PARAMETER(Data);
    UNREFERENCED_PARAMETER(Context);
    return Code == SERVICE_CONTROL_INTERROGATE ? NO_ERROR : ERROR_CALL_NOT_IMPLEMENTED;
}

static void Test(void)
{
    /* the driver's own shader (Mesa's Valhall assembler): stores 0x600df00d at the data buffer's start */
    static const UCHAR Shader[32] = {
        0x80, 0x00, 0x00, 0x00, 0x00, 0xc2, 0x91, 0x00, 0x81, 0x00, 0x00, 0x00, 0x00, 0xc3, 0x91, 0x00,
        0xc0, 0x0d, 0xf0, 0x0d, 0x60, 0xc0, 0x10, 0x01, 0x42, 0x00, 0x00, 0x18, 0x02, 0x40, 0x61, 0x78,
    };
    /* the same shader as Woa64GpuCompiler (Mesa's compiler) makes it from NIR: the store takes its address straight
     * from push constant 0. Odd runs use it. */
    static const UCHAR Compiled[16] = {
        0xc0, 0x0d, 0xf0, 0x0d, 0x60, 0xc0, 0x10, 0x01, 0x80, 0x00, 0x00, 0x18, 0x02, 0x40, 0x61, 0x78,
    };
    UCHAR In[sizeof(W64GPU_COMPUTE) + sizeof(Shader) + 8];
    UCHAR Out[sizeof(W64GPU_RESULT) + 16];
    W64GPU_COMPUTE *J = (W64GPU_COMPUTE *)In;
    W64GPU_RESULT *R = (W64GPU_RESULT *)Out;
    W64GPU_INFO Info;
    IO_STATUS_BLOCK Io;
    NTSTATUS Status = 0;
    HANDLE Gpu = NULL;
    ULONG64 V[4];
    ULONG Try, Run, Good = 0, i;
    const UCHAR *Code;

    memset(&Info, 0, sizeof(Info));
    /* the driver's run takes its time after boot (the firmware is read from Android's vendor partition) */
    for (Try = 0; Try < 90; Try++) {
        if (Gpu == NULL) {
            Gpu = Open(L"\\??\\Woa64Gpu", GENERIC_READ | GENERIC_WRITE, FILE_OPEN, &Status);
        }
        if (Gpu != NULL) {
            memset(&Info, 0, sizeof(Info));
            Status = NtDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, IOCTL_W64GPU_INFO, NULL, 0, &Info, sizeof(Info));
            if (NT_SUCCESS(Status) && Info.Ready) {
                break;
            }
        }
        SleepMs(2000);
    }
    V[0] = Try;
    V[1] = (ULONG)Status;
    V[2] = Gpu != NULL;
    Say("open: tries, status, opened", 3, V);
    if (Gpu == NULL || !NT_SUCCESS(Status) || !Info.Ready) {
        return;
    }
    V[0] = Info.GpuId;
    V[1] = Info.GlbVersion;
    V[2] = Info.Jobs;
    V[3] = Info.Restarts;
    Say("info: gpu id, glb version, jobs, restarts", 4, V);
    for (Run = 0; Run < 8; Run++) {
        memset(In, 0, sizeof(In));
        memset(Out, 0, sizeof(Out));
        J->Version = W64GPU_VERSION;
        Code = (Run & 1) ? Compiled : Shader;
        J->ShaderBytes = (Run & 1) ? sizeof(Compiled) : sizeof(Shader);
        J->InBytes = 8;
        J->OutBytes = 16;
        J->Groups[0] = 1u << (Run % 4);
        J->Groups[1] = 1;
        J->Groups[2] = 1;
        J->TimeoutMs = 1000;
        for (i = 0; i < J->ShaderBytes; i++) {
            In[sizeof(*J) + i] = Code[i];
        }
        for (i = 0; i < 8; i++) {
            In[sizeof(*J) + J->ShaderBytes + i] = 0x55;
        }
        Status = NtDeviceIoControlFile(Gpu, NULL, NULL, NULL, &Io, IOCTL_W64GPU_COMPUTE, In,
                                       sizeof(*J) + J->ShaderBytes + 8, Out, sizeof(Out));
        V[0] = (ULONG)Status;
        V[1] = (ULONG)R->Status;
        V[2] = R->Microseconds;
        V[3] = *(ULONG *)(Out + sizeof(*R));
        Say("job: status, job status, microseconds, word", 4, V);
        Good += NT_SUCCESS(Status) && R->Status == 0 && V[3] == 0x600df00d;
    }
    V[0] = Good;
    V[1] = Run;
    Say("done: good jobs, of", 2, V);
    NtClose(Gpu);
}

static VOID WINAPI ServiceMain(DWORD Argc, LPWSTR *Argv)
{
    NTSTATUS Status;

    UNREFERENCED_PARAMETER(Argc);
    UNREFERENCED_PARAMETER(Argv);
    gService = RegisterServiceCtrlHandlerExW(gName, Control, NULL);
    if (gService == NULL) {
        return;
    }
    Report(SERVICE_RUNNING);
    gLog = Open(L"\\??\\C:\\Data\\Users\\Public\\Documents\\Woa64Gpu.log", FILE_GENERIC_WRITE, FILE_OVERWRITE_IF, &Status);
    Say("Woa64GpuTest", 0, NULL);
    Test();
    if (gLog != NULL) {
        NtClose(gLog);
    }
    Report(SERVICE_STOPPED);
}

void Start(void)
{
    static SERVICE_TABLE_ENTRYW Table[] = { { gName, ServiceMain }, { NULL, NULL } };

    (void)StartServiceCtrlDispatcherW(Table);
    (void)NtTerminateProcess((HANDLE)(LONG_PTR)-1, 0);
}
