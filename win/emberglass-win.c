/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * emberglass-win.c - Native Windows ARM64 hardware telemetry & ETW FPS HUD
 * for Apple Silicon (Aurora Silicon Glass drivers).
 *
 * Reads live sensors directly from:
 *   - AppleSmcSensors (GUID_DEVINTERFACE_APPLE_SMC_SENSORS): 8 temps, 8 power/elec, lid, mTPL
 *   - AppleCpuFreqPep (\\.\AuroraCpuFreq): live P/E cluster MHz, thermal throttle, C1/C2 idle
 *   - AppleAopSensors (GUID_DEVINTERFACE_APPLE_AOP_SENSORS): hinge angle, ALS lux/CCT, accel, gyro
 *   - Win32 system APIs: CPU load %, RAM used/total, battery %/AC
 *   - Windows ETW (Microsoft-Windows-DXGI + Microsoft-Windows-DxgKrnl): PresentMon-style
 *     zero-injection FPS, frametime ms, 1% low FPS, and live frametime sparkline.
 *
 * Hotkeys:
 *   Shift+F12 : toggle HUD visibility
 *   Shift+F11 : cycle screen corner (TL -> TR -> BR -> BL)
 *   Shift+F10 : toggle compact / full sensors mode
 *
 * Built twice from this file:
 *   emberglass-win.exe : the overlay, a windowed program that never opens a terminal
 *   emberglass-cli.exe : the same for a terminal (--cli is its default), with
 *                        --cli, --json and --watch [ms]
 */

#define _WIN32_WINNT 0x0A00
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <setupapi.h>
#include <shellapi.h>
#include <evntrace.h>
#include <evntcons.h>
#include <initguid.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "resource.h"

/* ========================================================================= */
/* Driver IOCTL ABIs (matching Glass/drivers/Apple*Ioctl.h)                  */
/* ========================================================================= */

/* AppleSmcSensors: {7B8E4C1A-9F2D-4E53-A1C6-881550000001} */
DEFINE_GUID(EG_GUID_APPLE_SMC_SENSORS,
    0x7b8e4c1a, 0x9f2d, 0x4e53, 0xa1, 0xc6, 0x88, 0x15, 0x50, 0x00, 0x00, 0x01);

#define EG_IOCTL_SMC_GET_SNAPSHOT \
    CTL_CODE(0x8155u, 0x800u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define EG_SMC_TEMP_COUNT 8u
#define EG_SMC_ELEC_COUNT 8u

typedef struct {
    char     Key[4];
    char     Name[28];
    int32_t  MilliCelsius;
    uint32_t Valid;
} EG_SMC_TEMP_READING;

typedef struct {
    char     Key[4];
    char     Name[28];
    int32_t  MilliUnits;
    uint32_t UnitKind;
    uint32_t Valid;
    uint32_t Reserved;
} EG_SMC_ELEC_READING;

typedef struct {
    uint32_t Version;
    uint32_t Size;
    uint32_t SmcLinkUp;
    uint32_t SmcSessionUp;
    uint32_t VhfStarted;
    uint32_t OpRegionRegistered;
    uint32_t PollCount;
    uint32_t LidOpen;
    uint32_t LidValid;
    uint32_t PowerButtonDown;
    uint32_t ThermalPressure;
    uint32_t Reserved;
    int32_t  LastVhfStatus;
    int32_t  LastOpRegionStatus;
    int32_t  LastSmcStatus;
    uint32_t TempCount;
    uint32_t ElecCount;
    uint32_t FeatureGets;
    uint32_t FeatureSets;
    uint32_t InputSubmits;
    EG_SMC_TEMP_READING Temps[EG_SMC_TEMP_COUNT];
    EG_SMC_ELEC_READING Elecs[EG_SMC_ELEC_COUNT];
} EG_SMC_SNAPSHOT;

/* AppleAopSensors: {A8156F20-7C4E-4B19-9D21-6E8F4A12C301} */
DEFINE_GUID(EG_GUID_APPLE_AOP_SENSORS,
    0xa8156f20, 0x7c4e, 0x4b19, 0x9d, 0x21, 0x6e, 0x8f, 0x4a, 0x12, 0xc3, 0x01);

#define EG_IOCTL_AOP_GET_STATE \
    CTL_CODE(0x8156u, 0x800u, METHOD_BUFFERED, FILE_READ_DATA)

#define EG_AOP_BIT_LAS         (1u << 0)
#define EG_AOP_BIT_ACCEL       (1u << 1)
#define EG_AOP_BIT_GYRO        (1u << 2)
#define EG_AOP_BIT_DEVMOTION6  (1u << 3)
#define EG_AOP_BIT_ALS         (1u << 4)
#define EG_AOP_BIT_ALS_TEMP    (1u << 5)

typedef struct {
    uint32_t StructSize;
    uint32_t BootStage;
    uint32_t LastError;
    uint32_t DartError0;
    uint32_t DartExc0;
    uint32_t ServicesFound;
    uint32_t ServicesValid;
    uint32_t TotalServices;
    uint32_t AdtCalLoaded;
    uint32_t AlsModelId;
    char     AlsModel[16];
    uint32_t HingeAngleCentiDeg;
    int32_t  AccelX_1e4G;
    int32_t  AccelY_1e4G;
    int32_t  AccelZ_1e4G;
    int32_t  GyroX_1e2Dps;
    int32_t  GyroY_1e2Dps;
    int32_t  GyroZ_1e2Dps;
    int16_t  QuatX_1e4;
    int16_t  QuatY_1e4;
    int16_t  QuatZ_1e4;
    int16_t  QuatW_1e4;
    uint32_t AlsLux_1e2;
    uint32_t AlsCct_1e2K;
    int32_t  AlsTemp_1e2C;
    uint32_t LasSamples;
    uint32_t AccelSamples;
    uint32_t GyroSamples;
    uint32_t DevMotionSamples;
    uint32_t AlsSamples;
    uint32_t AlsTempSamples;
} EG_AOP_STATE;

/* AppleCpuFreqPep: \\.\AuroraCpuFreq */
#define EG_IOCTL_CPUFREQ_STATUS \
    CTL_CODE(0x8a31u, 0x800u, METHOD_BUFFERED, FILE_READ_ACCESS)

#define EG_CPUFREQ_MAX_DOMAINS 8u

typedef struct {
    ULONG     MinimumState;
    ULONG     MaximumState;
    ULONG     ThermalMaxState;
    ULONG     Members;
    ULONG     CurrentState;
    ULONG     DesiredState;
    ULONG     CurrentMhz;
    ULONG     MaxMhz;
    ULONG     LastStatus;
    ULONGLONG Requests;
    ULONGLONG Failures;
} EG_CPUFREQ_DOMAIN_STATUS;

typedef struct {
    ULONG     Version;
    ULONG     ChipId;
    ULONG     Domains;
    ULONG     RegisteredProcessors;
    ULONG     RegistrationStatus;
    ULONG     ThermalLevel;
    LONG      DieDeciC;
    LONG      SkinDeciC;
    ULONG     SmcPolls;
    ULONG     SmcConnected;
    ULONG     ThermalThrottleEvents;
    ULONG     IdleStatesAdvertised;
    ULONGLONG IdleExecutes;
    ULONGLONG DeepIdleExecutes;
    ULONGLONG Notifications[64];
    EG_CPUFREQ_DOMAIN_STATUS Domain[EG_CPUFREQ_MAX_DOMAINS];
} EG_CPUFREQ_STATUS;

/* ========================================================================= */
/* ETW PresentMon-style FPS & Frametime Tracker                              */
/* ========================================================================= */

/* Microsoft-Windows-DXGI: {CA11C036-0102-4A2D-A6AD-F03CFED5D3C9} */
static const GUID EG_ETW_DXGI_GUID = {
    0xca11c036u, 0x0102u, 0x4a2du,
    { 0xa6u, 0xadu, 0xf0u, 0x3cu, 0xfeu, 0xd5u, 0xd3u, 0xc9u }
};

/* Microsoft-Windows-DxgKrnl: {802EC45A-1E99-4B83-9920-87C98277BA9D} */
static const GUID EG_ETW_DXGKRNL_GUID = {
    0x802ec45au, 0x1e99u, 0x4b83u,
    { 0x99u, 0x20u, 0x87u, 0xc9u, 0x82u, 0x77u, 0xbau, 0x9du }
};

#define EG_ETW_SESSION_NAME "EmberglassFpsTrace"
#define EG_FT_RING_SIZE     120
#define EG_PID_SLOTS        16

typedef struct {
    DWORD    pid;
    uint64_t last_ts_100ns;
    uint32_t count_in_window;
    double   ft_ms[EG_FT_RING_SIZE];
    int      ft_head;
    int      ft_count;
} EG_PID_TRACKER;

typedef struct {
    CRITICAL_SECTION lock;
    volatile LONG    running;
    int              status; /* 0=off, 1=active, -1=need_admin, -2=err */
    ULONG            last_err;
    TRACEHANDLE      session_handle;
    TRACEHANDLE      trace_handle;
    HANDLE           thread;
    EG_PID_TRACKER   pids[EG_PID_SLOTS];
    DWORD            active_pid;
    double           fps;
    double           fps_1pct_low;
    double           frametime_ms;
    double           sparkline[96];
    int              spark_count;
} EG_FPS_STATE;

static EG_FPS_STATE g_fps;

static void fps_record_present(DWORD pid, uint64_t ts_100ns)
{
    if (pid == 0 || pid == GetCurrentProcessId())
        return;

    EnterCriticalSection(&g_fps.lock);
    EG_PID_TRACKER *slot = NULL;
    EG_PID_TRACKER *lru = &g_fps.pids[0];
    for (int i = 0; i < EG_PID_SLOTS; i++) {
        if (g_fps.pids[i].pid == pid) {
            slot = &g_fps.pids[i];
            break;
        }
        if (g_fps.pids[i].pid == 0 && !slot) {
            slot = &g_fps.pids[i];
        }
        if (g_fps.pids[i].last_ts_100ns < lru->last_ts_100ns) {
            lru = &g_fps.pids[i];
        }
    }
    if (!slot) {
        slot = lru;
        memset(slot, 0, sizeof(*slot));
    }
    if (slot->pid != pid) {
        memset(slot, 0, sizeof(*slot));
        slot->pid = pid;
    }

    if (slot->last_ts_100ns != 0 && ts_100ns > slot->last_ts_100ns) {
        double dt_ms = (double)(ts_100ns - slot->last_ts_100ns) / 10000.0;
        if (dt_ms >= 0.5 && dt_ms <= 2000.0) {
            slot->ft_ms[slot->ft_head] = dt_ms;
            slot->ft_head = (slot->ft_head + 1) % EG_FT_RING_SIZE;
            if (slot->ft_count < EG_FT_RING_SIZE)
                slot->ft_count++;
            slot->count_in_window++;
        }
    }
    slot->last_ts_100ns = ts_100ns;
    LeaveCriticalSection(&g_fps.lock);
}

static VOID WINAPI etw_event_callback(PEVENT_RECORD rec)
{
    if (!rec)
        return;

    const GUID *prov = &rec->EventHeader.ProviderId;
    USHORT eid = rec->EventHeader.EventDescriptor.Id;
    bool is_present = false;

    if (memcmp(prov, &EG_ETW_DXGI_GUID, sizeof(GUID)) == 0) {
        /* DXGI Present_Start (42), PresentMultiplaneOverlay_Start (55) */
        if (eid == 42 || eid == 55)
            is_present = true;
    } else if (memcmp(prov, &EG_ETW_DXGKRNL_GUID, sizeof(GUID)) == 0) {
        /* DxgKrnl Present_Start (184) / Flip (168) / Blit (166) */
        if (eid == 184 || eid == 168)
            is_present = true;
    }

    if (is_present) {
        uint64_t ts = (uint64_t)rec->EventHeader.TimeStamp.QuadPart;
        fps_record_present(rec->EventHeader.ProcessId, ts);
    }
}

static DWORD WINAPI etw_thread_proc(LPVOID arg)
{
    (void)arg;
    struct {
        EVENT_TRACE_PROPERTIES props;
        char name[128];
    } buf;

    memset(&buf, 0, sizeof(buf));
    buf.props.Wnode.BufferSize = sizeof(buf);
    buf.props.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    buf.props.Wnode.ClientContext = 1; /* QPC */
    buf.props.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    buf.props.LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

    /* Stop any stale session from an earlier crash */
    ControlTraceA(0, EG_ETW_SESSION_NAME, &buf.props, EVENT_TRACE_CONTROL_STOP);

    memset(&buf, 0, sizeof(buf));
    buf.props.Wnode.BufferSize = sizeof(buf);
    buf.props.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
    buf.props.Wnode.ClientContext = 1;
    buf.props.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
    buf.props.BufferSize = 64;
    buf.props.MinimumBuffers = 4;
    buf.props.MaximumBuffers = 16;
    buf.props.FlushTimer = 1;
    buf.props.LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);

    ULONG rc = StartTraceA(&g_fps.session_handle, EG_ETW_SESSION_NAME, &buf.props);
    if (rc == ERROR_ACCESS_DENIED) {
        g_fps.status = -1;
        g_fps.last_err = rc;
        return 0;
    }
    if (rc != ERROR_SUCCESS) {
        g_fps.status = -2;
        g_fps.last_err = rc;
        return 0;
    }

    /* Enable DXGI (all present events) and DxgKrnl (keyword 0x1 = Base/Present) */
    EnableTraceEx2(g_fps.session_handle, &EG_ETW_DXGI_GUID,
                   EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_INFORMATION,
                   0xFFFFFFFFFFFFFFFFULL, 0, 0, NULL);
    EnableTraceEx2(g_fps.session_handle, &EG_ETW_DXGKRNL_GUID,
                   EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_INFORMATION,
                   0x1ULL, 0, 0, NULL);

    EVENT_TRACE_LOGFILEA log;
    memset(&log, 0, sizeof(log));
    log.LoggerName = (LPSTR)EG_ETW_SESSION_NAME;
    log.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    log.EventRecordCallback = etw_event_callback;

    g_fps.trace_handle = OpenTraceA(&log);
    if (g_fps.trace_handle == INVALID_PROCESSTRACE_HANDLE) {
        g_fps.status = -2;
        g_fps.last_err = GetLastError();
        ControlTraceA(g_fps.session_handle, EG_ETW_SESSION_NAME, &buf.props, EVENT_TRACE_CONTROL_STOP);
        g_fps.session_handle = 0;
        return 0;
    }

    g_fps.status = 1;
    ProcessTrace(&g_fps.trace_handle, 1, NULL, NULL);

    CloseTrace(g_fps.trace_handle);
    g_fps.trace_handle = 0;
    return 0;
}

static void fps_start(void)
{
    InitializeCriticalSection(&g_fps.lock);
    g_fps.running = 1;
    g_fps.thread = CreateThread(NULL, 0, etw_thread_proc, NULL, 0, NULL);
}

static void fps_stop(void)
{
    g_fps.running = 0;
    if (g_fps.session_handle) {
        struct {
            EVENT_TRACE_PROPERTIES props;
            char name[128];
        } buf;
        memset(&buf, 0, sizeof(buf));
        buf.props.Wnode.BufferSize = sizeof(buf);
        buf.props.LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        ControlTraceA(g_fps.session_handle, EG_ETW_SESSION_NAME, &buf.props, EVENT_TRACE_CONTROL_STOP);
        g_fps.session_handle = 0;
    }
    if (g_fps.thread) {
        WaitForSingleObject(g_fps.thread, 1500);
        CloseHandle(g_fps.thread);
        g_fps.thread = NULL;
    }
    DeleteCriticalSection(&g_fps.lock);
}

static int cmp_double_desc(const void *a, const void *b)
{
    double da = *(const double *)a;
    double db = *(const double *)b;
    return (db > da) - (db < da);
}

static void fps_update_metrics(void)
{
    HWND fg = GetForegroundWindow();
    DWORD fg_pid = 0;
    if (fg)
        GetWindowThreadProcessId(fg, &fg_pid);

    EnterCriticalSection(&g_fps.lock);
    EG_PID_TRACKER *best = NULL;
    uint32_t best_cnt = 0;
    for (int i = 0; i < EG_PID_SLOTS; i++) {
        EG_PID_TRACKER *s = &g_fps.pids[i];
        if (s->pid == 0 || s->count_in_window == 0)
            continue;
        if (s->pid == fg_pid) {
            best = s;
            break;
        }
        if (s->count_in_window > best_cnt) {
            best_cnt = s->count_in_window;
            best = s;
        }
    }

    if (best && best->ft_count > 0) {
        g_fps.active_pid = best->pid;
        int n = best->ft_count;
        double sum = 0.0;
        double sorted[EG_FT_RING_SIZE];
        int start = (best->ft_head - n + EG_FT_RING_SIZE) % EG_FT_RING_SIZE;
        int sc = n > 96 ? 96 : n;
        int sstart = (best->ft_head - sc + EG_FT_RING_SIZE) % EG_FT_RING_SIZE;

        for (int i = 0; i < n; i++) {
            double v = best->ft_ms[(start + i) % EG_FT_RING_SIZE];
            sum += v;
            sorted[i] = v;
        }
        for (int i = 0; i < sc; i++) {
            g_fps.sparkline[i] = best->ft_ms[(sstart + i) % EG_FT_RING_SIZE];
        }
        g_fps.spark_count = sc;

        double avg_ms = sum / (double)n;
        g_fps.frametime_ms = avg_ms;
        g_fps.fps = avg_ms > 0.01 ? (1000.0 / avg_ms) : 0.0;

        qsort(sorted, (size_t)n, sizeof(double), cmp_double_desc);
        int top1 = (n + 99) / 100;
        if (top1 < 1) top1 = 1;
        double slow_sum = 0.0;
        for (int i = 0; i < top1; i++)
            slow_sum += sorted[i];
        double slow_avg = slow_sum / (double)top1;
        g_fps.fps_1pct_low = slow_avg > 0.01 ? (1000.0 / slow_avg) : 0.0;
    } else {
        g_fps.fps = 0.0;
        g_fps.fps_1pct_low = 0.0;
        g_fps.frametime_ms = 0.0;
        g_fps.active_pid = 0;
    }

    for (int i = 0; i < EG_PID_SLOTS; i++)
        g_fps.pids[i].count_in_window = 0;

    LeaveCriticalSection(&g_fps.lock);
}

/* ========================================================================= */
/* Hardware Sensor Poller                                                    */
/* ========================================================================= */

typedef struct {
    bool              has_smc;
    EG_SMC_SNAPSHOT   smc;
    bool              has_aop;
    EG_AOP_STATE      aop;
    bool              has_pep;
    EG_CPUFREQ_STATUS pep;

    double            cpu_load_pct;
    double            ram_used_gb;
    double            ram_total_gb;
    int               bat_pct;
    bool              ac_online;
    bool              has_bat;

    /* FPS snapshot */
    int               etw_status;
    DWORD             fps_pid;
    double            fps;
    double            fps_1pct;
    double            ft_ms;
    double            sparkline[96];
    int               spark_count;
} EG_SAMPLE;

static HANDLE g_smc_dev = INVALID_HANDLE_VALUE;
static HANDLE g_aop_dev = INVALID_HANDLE_VALUE;
static HANDLE g_pep_dev = INVALID_HANDLE_VALUE;
static ULONGLONG g_prev_idle = 0, g_prev_kern = 0, g_prev_user = 0;

static HANDLE open_interface_guid(const GUID *guid)
{
    HDEVINFO info = SetupDiGetClassDevsA(guid, NULL, NULL,
                                         DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (info == INVALID_HANDLE_VALUE)
        return INVALID_HANDLE_VALUE;

    SP_DEVICE_INTERFACE_DATA ifdata;
    memset(&ifdata, 0, sizeof(ifdata));
    ifdata.cbSize = sizeof(ifdata);

    HANDLE h = INVALID_HANDLE_VALUE;
    if (SetupDiEnumDeviceInterfaces(info, NULL, guid, 0, &ifdata)) {
        DWORD needed = 0;
        SetupDiGetDeviceInterfaceDetailA(info, &ifdata, NULL, 0, &needed, NULL);
        if (needed > 0) {
            PSP_DEVICE_INTERFACE_DETAIL_DATA_A det =
                (PSP_DEVICE_INTERFACE_DETAIL_DATA_A)malloc(needed);
            if (det) {
                det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
                if (SetupDiGetDeviceInterfaceDetailA(info, &ifdata, det, needed, NULL, NULL)) {
                    h = CreateFileA(det->DevicePath, GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                }
                free(det);
            }
        }
    }
    SetupDiDestroyDeviceInfoList(info);
    return h;
}

static ULONGLONG ft_to_u64(FILETIME ft)
{
    return ((ULONGLONG)ft.dwHighDateTime << 32) | (ULONGLONG)ft.dwLowDateTime;
}

static void poll_sample(EG_SAMPLE *out, bool use_etw)
{
    memset(out, 0, sizeof(*out));
    DWORD bytes = 0;

    if (g_smc_dev == INVALID_HANDLE_VALUE)
        g_smc_dev = open_interface_guid(&EG_GUID_APPLE_SMC_SENSORS);
    if (g_smc_dev != INVALID_HANDLE_VALUE) {
        if (DeviceIoControl(g_smc_dev, EG_IOCTL_SMC_GET_SNAPSHOT,
                            NULL, 0, &out->smc, sizeof(out->smc), &bytes, NULL) &&
            bytes >= sizeof(EG_SMC_SNAPSHOT)) {
            out->has_smc = true;
        } else {
            CloseHandle(g_smc_dev);
            g_smc_dev = INVALID_HANDLE_VALUE;
        }
    }

    if (g_aop_dev == INVALID_HANDLE_VALUE)
        g_aop_dev = open_interface_guid(&EG_GUID_APPLE_AOP_SENSORS);
    if (g_aop_dev != INVALID_HANDLE_VALUE) {
        if (DeviceIoControl(g_aop_dev, EG_IOCTL_AOP_GET_STATE,
                            NULL, 0, &out->aop, sizeof(out->aop), &bytes, NULL) &&
            bytes >= sizeof(EG_AOP_STATE)) {
            out->has_aop = true;
        } else {
            CloseHandle(g_aop_dev);
            g_aop_dev = INVALID_HANDLE_VALUE;
        }
    }

    if (g_pep_dev == INVALID_HANDLE_VALUE) {
        g_pep_dev = CreateFileA("\\\\.\\AuroraCpuFreq", GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE,
                                NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    if (g_pep_dev != INVALID_HANDLE_VALUE) {
        if (DeviceIoControl(g_pep_dev, EG_IOCTL_CPUFREQ_STATUS,
                            NULL, 0, &out->pep, sizeof(out->pep), &bytes, NULL) &&
            bytes >= sizeof(EG_CPUFREQ_STATUS)) {
            out->has_pep = true;
        } else {
            CloseHandle(g_pep_dev);
            g_pep_dev = INVALID_HANDLE_VALUE;
        }
    }

    /* CPU load */
    FILETIME ft_idle, ft_kern, ft_user;
    if (GetSystemTimes(&ft_idle, &ft_kern, &ft_user)) {
        ULONGLONG idle = ft_to_u64(ft_idle);
        ULONGLONG kern = ft_to_u64(ft_kern);
        ULONGLONG user = ft_to_u64(ft_user);
        if (g_prev_kern != 0) {
            ULONGLONG di = idle - g_prev_idle;
            ULONGLONG dt = (kern - g_prev_kern) + (user - g_prev_user);
            if (dt > 0) {
                double busy = (double)(dt > di ? (dt - di) : 0) * 100.0 / (double)dt;
                if (busy < 0.0) busy = 0.0;
                if (busy > 100.0) busy = 100.0;
                out->cpu_load_pct = busy;
            }
        }
        g_prev_idle = idle;
        g_prev_kern = kern;
        g_prev_user = user;
    }

    /* RAM */
    MEMORYSTATUSEX mem;
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        out->ram_total_gb = (double)mem.ullTotalPhys / (1024.0 * 1024.0 * 1024.0);
        out->ram_used_gb = (double)(mem.ullTotalPhys - mem.ullAvailPhys) /
                           (1024.0 * 1024.0 * 1024.0);
    }

    /* Battery */
    SYSTEM_POWER_STATUS sps;
    if (GetSystemPowerStatus(&sps) && sps.BatteryLifePercent <= 100) {
        out->has_bat = true;
        out->bat_pct = (int)sps.BatteryLifePercent;
        out->ac_online = (sps.ACLineStatus == 1);
    }

    if (use_etw) {
        fps_update_metrics();
        EnterCriticalSection(&g_fps.lock);
        out->etw_status = g_fps.status;
        out->fps_pid = g_fps.active_pid;
        out->fps = g_fps.fps;
        out->fps_1pct = g_fps.fps_1pct_low;
        out->ft_ms = g_fps.frametime_ms;
        out->spark_count = g_fps.spark_count;
        memcpy(out->sparkline, g_fps.sparkline, sizeof(out->sparkline));
        LeaveCriticalSection(&g_fps.lock);
    }
}

/* ========================================================================= */
/* CLI / JSON Formatters                                                     */
/* ========================================================================= */

static void print_cli(const EG_SAMPLE *s)
{
    printf("=== Emberglass Windows ARM64 Telemetry ===\n");
    printf("CPU Load : %5.1f %%    RAM: %.1f / %.1f GiB",
           s->cpu_load_pct, s->ram_used_gb, s->ram_total_gb);
    if (s->has_bat)
        printf("    Battery: %d%% (%s)", s->bat_pct, s->ac_online ? "AC" : "BAT");
    printf("\n");

    if (s->has_pep) {
        printf("CPU PEP  : chip=0x%04lx thermal_lvl=%lu die=%.1fC throttles=%lu\n",
               s->pep.ChipId, s->pep.ThermalLevel,
               (double)s->pep.DieDeciC / 10.0, s->pep.ThermalThrottleEvents);
        for (ULONG i = 0; i < s->pep.Domains && i < EG_CPUFREQ_MAX_DOMAINS; i++) {
            const EG_CPUFREQ_DOMAIN_STATUS *d = &s->pep.Domain[i];
            printf("  Cluster %lu (%lu cores): %4lu / %4lu MHz (P%lu/%lu)\n",
                   i, d->Members, d->CurrentMhz, d->MaxMhz,
                   d->CurrentState, d->MaximumState);
        }
    } else {
        printf("CPU PEP  : unavailable (\\\\.\\AuroraCpuFreq)\n");
    }

    if (s->has_smc) {
        printf("SMC Hub  : session=%u lid=%s mTPL=%u polls=%u\n",
               s->smc.SmcSessionUp,
               s->smc.LidValid ? (s->smc.LidOpen ? "open" : "closed") : "n/a",
               s->smc.ThermalPressure, s->smc.PollCount);
        for (uint32_t i = 0; i < EG_SMC_TEMP_COUNT; i++) {
            const EG_SMC_TEMP_READING *t = &s->smc.Temps[i];
            if (t->Valid) {
                printf("  Temp [%.4s] %-16s : %5.1f C\n",
                       t->Key, t->Name, (double)t->MilliCelsius / 1000.0);
            }
        }
        for (uint32_t i = 0; i < EG_SMC_ELEC_COUNT; i++) {
            const EG_SMC_ELEC_READING *e = &s->smc.Elecs[i];
            if (e->Valid) {
                const char *unit = (e->UnitKind == 1) ? "W" :
                                   (e->UnitKind == 2) ? "V" :
                                   (e->UnitKind == 3) ? "A" : "lvl";
                double val = (e->UnitKind == 4) ? (double)e->MilliUnits
                                                : ((double)e->MilliUnits / 1000.0);
                printf("  Elec [%.4s] %-16s : %6.2f %s\n",
                       e->Key, e->Name, val, unit);
            }
        }
    } else {
        printf("SMC Hub  : unavailable (AppleSmcSensors)\n");
    }

    if (s->has_aop) {
        printf("AOP Hub  : stage=%u services=0x%x valid=0x%x als_model=%s\n",
               s->aop.BootStage, s->aop.ServicesFound, s->aop.ServicesValid,
               s->aop.AlsModel[0] ? s->aop.AlsModel : "unknown");
        if (s->aop.ServicesValid & EG_AOP_BIT_LAS)
            printf("  Hinge Angle : %.2f deg (%u samples)\n",
                   (double)s->aop.HingeAngleCentiDeg / 100.0, s->aop.LasSamples);
        if (s->aop.ServicesValid & EG_AOP_BIT_ALS)
            printf("  ALS         : %.1f lux, %.0f K (%u samples)\n",
                   (double)s->aop.AlsLux_1e2 / 100.0,
                   (double)s->aop.AlsCct_1e2K / 100.0, s->aop.AlsSamples);
        if (s->aop.ServicesValid & EG_AOP_BIT_ALS_TEMP)
            printf("  ALS Temp    : %.2f C\n", (double)s->aop.AlsTemp_1e2C / 100.0);
        if (s->aop.ServicesValid & EG_AOP_BIT_ACCEL)
            printf("  Accel (G)   : X=%+.3f Y=%+.3f Z=%+.3f\n",
                   (double)s->aop.AccelX_1e4G / 10000.0,
                   (double)s->aop.AccelY_1e4G / 10000.0,
                   (double)s->aop.AccelZ_1e4G / 10000.0);
        if (s->aop.ServicesValid & EG_AOP_BIT_GYRO)
            printf("  Gyro (dps)  : X=%+.2f Y=%+.2f Z=%+.2f\n",
                   (double)s->aop.GyroX_1e2Dps / 100.0,
                   (double)s->aop.GyroY_1e2Dps / 100.0,
                   (double)s->aop.GyroZ_1e2Dps / 100.0);
    } else {
        printf("AOP Hub  : unavailable (AppleAopSensors)\n");
    }
}

static void print_json(const EG_SAMPLE *s)
{
    printf("{\"cpu_load_pct\":%.1f,\"ram_used_gb\":%.2f,\"ram_total_gb\":%.2f",
           s->cpu_load_pct, s->ram_used_gb, s->ram_total_gb);
    if (s->has_bat)
        printf(",\"bat_pct\":%d,\"ac_online\":%s", s->bat_pct, s->ac_online ? "true" : "false");
    printf(",\"has_smc\":%s,\"has_pep\":%s,\"has_aop\":%s",
           s->has_smc ? "true" : "false",
           s->has_pep ? "true" : "false",
           s->has_aop ? "true" : "false");
    if (s->has_smc) {
        printf(",\"temps\":{");
        bool first = true;
        for (uint32_t i = 0; i < EG_SMC_TEMP_COUNT; i++) {
            if (!s->smc.Temps[i].Valid) continue;
            if (!first) printf(",");
            first = false;
            printf("\"%.4s\":%.2f", s->smc.Temps[i].Key,
                   (double)s->smc.Temps[i].MilliCelsius / 1000.0);
        }
        printf("},\"elec\":{");
        first = true;
        for (uint32_t i = 0; i < EG_SMC_ELEC_COUNT; i++) {
            if (!s->smc.Elecs[i].Valid) continue;
            if (!first) printf(",");
            first = false;
            double v = (s->smc.Elecs[i].UnitKind == 4)
                       ? (double)s->smc.Elecs[i].MilliUnits
                       : ((double)s->smc.Elecs[i].MilliUnits / 1000.0);
            printf("\"%.4s\":%.3f", s->smc.Elecs[i].Key, v);
        }
        printf("}");
    }
    if (s->has_aop) {
        printf(",\"aop\":{\"hinge_deg\":%.2f,\"als_lux\":%.1f,\"als_cct_k\":%.0f,"
               "\"accel_g\":[%.3f,%.3f,%.3f],\"gyro_dps\":[%.2f,%.2f,%.2f]}",
               (double)s->aop.HingeAngleCentiDeg / 100.0,
               (double)s->aop.AlsLux_1e2 / 100.0,
               (double)s->aop.AlsCct_1e2K / 100.0,
               (double)s->aop.AccelX_1e4G / 10000.0,
               (double)s->aop.AccelY_1e4G / 10000.0,
               (double)s->aop.AccelZ_1e4G / 10000.0,
               (double)s->aop.GyroX_1e2Dps / 100.0,
               (double)s->aop.GyroY_1e2Dps / 100.0,
               (double)s->aop.GyroZ_1e2Dps / 100.0);
    }
    printf("}\n");
}

/* ========================================================================= */
/* Borderless Transparent Click-Through HUD Overlay + System Tray            */
/* ========================================================================= */

#define EG_HUD_CLASS    "EmberglassHudOverlay"
#define EG_TIMER_POLL   1
#define EG_WM_TRAY      (WM_APP + 1)
#define EG_WM_SHOW      (WM_APP + 2) /* a second start: show the overlay of the first one */
#define EG_HK_TOGGLE    101
#define EG_HK_CORNER    102
#define EG_HK_MODE      103
#define EG_CMD_TOGGLE   201
#define EG_CMD_MODE     202
#define EG_CMD_CORNER   203
#define EG_CMD_EXIT     204

static HWND            g_hwnd = NULL;
static HFONT           g_font_title = NULL;
static HFONT           g_font_body = NULL;
static HFONT           g_font_small = NULL;
static EG_SAMPLE       g_sample;
static bool            g_visible = true;
static bool            g_compact = false;
static int             g_corner = 0; /* 0=TL, 1=TR, 2=BR, 3=BL */
static bool            g_use_etw = true;
static NOTIFYICONDATAA g_nid;
static bool            g_tray = true;
static UINT            g_msg_taskbar = 0;

static COLORREF temp_color(double deg_c)
{
    if (deg_c >= 90.0) return RGB(255, 92, 92);   /* Hot red */
    if (deg_c >= 70.0) return RGB(255, 196, 76);  /* Warm amber */
    return RGB(126, 232, 168);                    /* Cool mint */
}

static void position_hud(void)
{
    if (!g_hwnd)
        return;

    int w = g_compact ? 310 : 350;
    int h = g_compact ? 172 : 340;
    RECT wa;
    SystemParametersInfoA(SPI_GETWORKAREA, 0, &wa, 0);
    int pad = 14;
    int x = wa.left + pad;
    int y = wa.top + pad;

    if (g_corner == 1 || g_corner == 2)
        x = wa.right - w - pad;
    if (g_corner == 2 || g_corner == 3)
        y = wa.bottom - h - pad;

    SetWindowPos(g_hwnd, HWND_TOPMOST, x, y, w, h,
                 SWP_NOACTIVATE | (g_visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW));
}

static void draw_kv(HDC hdc, int x, int y, const char *label, const char *val, COLORREF val_col)
{
    SetTextColor(hdc, RGB(158, 170, 188));
    TextOutA(hdc, x, y, label, (int)strlen(label));
    SetTextColor(hdc, val_col);
    TextOutA(hdc, x + 94, y, val, (int)strlen(val));
}

static void paint_hud(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc;
    GetClientRect(hwnd, &rc);

    /* Double-buffer to avoid flicker */
    HDC memdc = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
    HGDIOBJ oldbmp = SelectObject(memdc, bmp);

    HBRUSH bg = CreateSolidBrush(RGB(14, 17, 23));
    FillRect(memdc, &rc, bg);
    DeleteObject(bg);

    HPEN border = CreatePen(PS_SOLID, 1, RGB(58, 70, 90));
    HGDIOBJ oldpen = SelectObject(memdc, border);
    HGDIOBJ oldbr = SelectObject(memdc, GetStockObject(NULL_BRUSH));
    Rectangle(memdc, 0, 0, rc.right, rc.bottom);
    SelectObject(memdc, oldbr);
    SelectObject(memdc, oldpen);
    DeleteObject(border);

    SetBkMode(memdc, TRANSPARENT);
    int y = 10;
    char buf[128];

    /* Header: Emberglass + FPS */
    SelectObject(memdc, g_font_title);
    SetTextColor(memdc, RGB(102, 204, 255));
    TextOutA(memdc, 12, y, "EMBERGLASS", 10);

    if (g_sample.etw_status == 1 && g_sample.fps > 0.1) {
        snprintf(buf, sizeof(buf), "%.0f FPS  %.1fms  1%%:%.0f",
                 g_sample.fps, g_sample.ft_ms, g_sample.fps_1pct);
        SetTextColor(memdc, g_sample.fps >= 55.0 ? RGB(118, 240, 146)
                           : g_sample.fps >= 30.0 ? RGB(255, 206, 86)
                                                  : RGB(255, 96, 96));
    } else if (g_sample.etw_status == -1) {
        snprintf(buf, sizeof(buf), "FPS: run as Admin");
        SetTextColor(memdc, RGB(200, 160, 96));
    } else if (!g_use_etw) {
        snprintf(buf, sizeof(buf), "FPS: off");
        SetTextColor(memdc, RGB(130, 140, 155));
    } else {
        snprintf(buf, sizeof(buf), "FPS: idle");
        SetTextColor(memdc, RGB(140, 152, 168));
    }
    TextOutA(memdc, 118, y, buf, (int)strlen(buf));
    y += 22;

    /* Frametime sparkline box */
    RECT gbox = { 12, y, rc.right - 12, y + 32 };
    HBRUSH gbg = CreateSolidBrush(RGB(22, 27, 36));
    FillRect(memdc, &gbox, gbg);
    DeleteObject(gbg);
    if (g_sample.spark_count > 1) {
        HPEN spen = CreatePen(PS_SOLID, 1, RGB(94, 218, 160));
        SelectObject(memdc, spen);
        int gw = gbox.right - gbox.left - 2;
        int gh = gbox.bottom - gbox.top - 2;
        for (int i = 0; i < g_sample.spark_count; i++) {
            double ft = g_sample.sparkline[i];
            if (ft > 50.0) ft = 50.0;
            int px = gbox.left + 1 + (i * gw) / (g_sample.spark_count - 1);
            int py = gbox.bottom - 1 - (int)((ft / 50.0) * gh);
            if (i == 0) MoveToEx(memdc, px, py, NULL);
            else        LineTo(memdc, px, py);
        }
        DeleteObject(spen);
    }
    y += 38;

    SelectObject(memdc, g_font_body);

    /* Core thermals + Power */
    if (g_sample.has_smc) {
        double soc = g_sample.smc.Temps[0].Valid ? g_sample.smc.Temps[0].MilliCelsius / 1000.0 : -1.0;
        double cpu = g_sample.smc.Temps[1].Valid ? g_sample.smc.Temps[1].MilliCelsius / 1000.0 : -1.0;
        double gpu = g_sample.smc.Temps[2].Valid ? g_sample.smc.Temps[2].MilliCelsius / 1000.0 : -1.0;
        double sys_w = g_sample.smc.Elecs[0].Valid ? g_sample.smc.Elecs[0].MilliUnits / 1000.0 : -1.0;

        if (soc > 0.0) {
            snprintf(buf, sizeof(buf), "%.0f C  (P:%.0f  G:%.0f)",
                     soc, cpu > 0 ? cpu : 0, gpu > 0 ? gpu : 0);
            draw_kv(memdc, 12, y, "SoC Die", buf, temp_color(soc));
            y += 18;
        }
        if (sys_w >= 0.0) {
            double ac_w = g_sample.smc.Elecs[1].Valid ? g_sample.smc.Elecs[1].MilliUnits / 1000.0 : -1.0;
            if (ac_w > 0.1)
                snprintf(buf, sizeof(buf), "%.1f W  (AC %.1f W)  mTPL %u",
                         sys_w, ac_w, g_sample.smc.ThermalPressure);
            else
                snprintf(buf, sizeof(buf), "%.1f W  mTPL %u",
                         sys_w, g_sample.smc.ThermalPressure);
            draw_kv(memdc, 12, y, "Power", buf, RGB(236, 240, 248));
            y += 18;
        }
    }

    /* CPU Clocks + Load */
    if (g_sample.has_pep && g_sample.pep.Domains >= 2) {
        snprintf(buf, sizeof(buf), "P:%lu  E:%lu MHz  (%4.1f%%)",
                 g_sample.pep.Domain[1].CurrentMhz,
                 g_sample.pep.Domain[0].CurrentMhz,
                 g_sample.cpu_load_pct);
    } else {
        snprintf(buf, sizeof(buf), "%.1f%% load", g_sample.cpu_load_pct);
    }
    draw_kv(memdc, 12, y, "CPU", buf, RGB(220, 232, 248));
    y += 18;

    /* RAM + Battery */
    if (g_sample.has_bat) {
        snprintf(buf, sizeof(buf), "%.1f/%.0fG  Bat %d%% %s",
                 g_sample.ram_used_gb, g_sample.ram_total_gb,
                 g_sample.bat_pct, g_sample.ac_online ? "AC" : "");
    } else {
        snprintf(buf, sizeof(buf), "%.1f / %.1f GiB",
                 g_sample.ram_used_gb, g_sample.ram_total_gb);
    }
    draw_kv(memdc, 12, y, "RAM/Bat", buf, RGB(208, 220, 236));
    y += 18;

    if (!g_compact) {
        y += 4;
        /* Extended thermals */
        if (g_sample.has_smc) {
            double skin = g_sample.smc.Temps[3].Valid ? g_sample.smc.Temps[3].MilliCelsius / 1000.0 : -1.0;
            double ssd  = g_sample.smc.Temps[4].Valid ? g_sample.smc.Temps[4].MilliCelsius / 1000.0 : -1.0;
            double bat  = g_sample.smc.Temps[5].Valid ? g_sample.smc.Temps[5].MilliCelsius / 1000.0 : -1.0;
            double wifi = g_sample.smc.Temps[6].Valid ? g_sample.smc.Temps[6].MilliCelsius / 1000.0 : -1.0;
            double chg  = g_sample.smc.Temps[7].Valid ? g_sample.smc.Temps[7].MilliCelsius / 1000.0 : -1.0;

            snprintf(buf, sizeof(buf), "SSD:%.0f  Bat:%.0f  Amb:%.0f C",
                     ssd > 0 ? ssd : 0, bat > 0 ? bat : 0, skin > 0 ? skin : 0);
            draw_kv(memdc, 12, y, "Board", buf, RGB(196, 212, 228));
            y += 18;

            snprintf(buf, sizeof(buf), "WiFi:%.0f  Chg:%.0f C  Lid:%s",
                     wifi > 0 ? wifi : 0, chg > 0 ? chg : 0,
                     g_sample.smc.LidOpen ? "Open" : "Closed");
            draw_kv(memdc, 12, y, "Aux", buf, RGB(196, 212, 228));
            y += 18;

            double r1 = g_sample.smc.Elecs[2].Valid ? g_sample.smc.Elecs[2].MilliUnits / 1000.0 : 0.0;
            double r2 = g_sample.smc.Elecs[3].Valid ? g_sample.smc.Elecs[3].MilliUnits / 1000.0 : 0.0;
            double bv = g_sample.smc.Elecs[5].Valid ? g_sample.smc.Elecs[5].MilliUnits / 1000.0 : 0.0;
            snprintf(buf, sizeof(buf), "3.8V:%.1fW  HP:%.1fW  Vbat:%.2fV", r1, r2, bv);
            draw_kv(memdc, 12, y, "Rails", buf, RGB(188, 206, 226));
            y += 18;
        }

        /* AOP sensors: Hinge, ALS, Accel, Gyro */
        if (g_sample.has_aop) {
            snprintf(buf, sizeof(buf), "%.1f deg   ALS: %.0f lux (%.0fK)",
                     (double)g_sample.aop.HingeAngleCentiDeg / 100.0,
                     (double)g_sample.aop.AlsLux_1e2 / 100.0,
                     (double)g_sample.aop.AlsCct_1e2K / 100.0);
            draw_kv(memdc, 12, y, "Hinge/ALS", buf, RGB(174, 214, 248));
            y += 18;

            snprintf(buf, sizeof(buf), "%+.2f %+.2f %+.2f G",
                     (double)g_sample.aop.AccelX_1e4G / 10000.0,
                     (double)g_sample.aop.AccelY_1e4G / 10000.0,
                     (double)g_sample.aop.AccelZ_1e4G / 10000.0);
            draw_kv(memdc, 12, y, "Accel", buf, RGB(174, 214, 248));
            y += 18;

            snprintf(buf, sizeof(buf), "%+.1f %+.1f %+.1f dps",
                     (double)g_sample.aop.GyroX_1e2Dps / 100.0,
                     (double)g_sample.aop.GyroY_1e2Dps / 100.0,
                     (double)g_sample.aop.GyroZ_1e2Dps / 100.0);
            draw_kv(memdc, 12, y, "Gyro", buf, RGB(174, 214, 248));
            y += 18;
        } else {
            draw_kv(memdc, 12, y, "AOP", "waiting for AppleAopSensors", RGB(150, 155, 165));
            y += 18;
        }

        SelectObject(memdc, g_font_small);
        SetTextColor(memdc, RGB(108, 120, 138));
        TextOutA(memdc, 12, rc.bottom - 20,
                 "Shift+F12 Toggle | Shift+F11 Corner | Shift+F10 Mode", 52);
    }

    BitBlt(hdc, 0, 0, rc.right, rc.bottom, memdc, 0, 0, SRCCOPY);
    SelectObject(memdc, oldbmp);
    DeleteObject(bmp);
    DeleteDC(memdc);
    EndPaint(hwnd, &ps);
}

static void show_tray_menu(HWND hwnd)
{
    POINT pt;
    GetCursorPos(&pt);
    HMENU m = CreatePopupMenu();
    AppendMenuA(m, MF_STRING, EG_CMD_TOGGLE, g_visible ? "Hide HUD (Shift+F12)" : "Show HUD (Shift+F12)");
    AppendMenuA(m, MF_STRING, EG_CMD_MODE,   g_compact ? "Full Sensors (Shift+F10)" : "Compact Mode (Shift+F10)");
    AppendMenuA(m, MF_STRING, EG_CMD_CORNER, "Next Corner (Shift+F11)");
    AppendMenuA(m, MF_SEPARATOR, 0, NULL);
    AppendMenuA(m, MF_STRING, EG_CMD_EXIT,   "Exit Emberglass");
    SetForegroundWindow(hwnd);
    TrackPopupMenu(m, TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, NULL);
    DestroyMenu(m);
}

static LRESULT CALLBACK hud_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == g_msg_taskbar && msg != 0) { /* Explorer was started (again) */
        if (g_tray)
            Shell_NotifyIconA(NIM_ADD, &g_nid);
        return 0;
    }

    switch (msg) {
    case EG_WM_SHOW:
        g_visible = true;
        position_hud();
        return 0;

    case WM_TIMER:
        if (wp == EG_TIMER_POLL) {
            poll_sample(&g_sample, g_use_etw);
            if (g_sample.has_smc && g_sample.smc.Temps[0].Valid) {
                snprintf(g_nid.szTip, sizeof(g_nid.szTip),
                         "Emberglass: %.0fC | %.1fW | %.0f FPS",
                         g_sample.smc.Temps[0].MilliCelsius / 1000.0,
                         g_sample.smc.Elecs[0].Valid ? g_sample.smc.Elecs[0].MilliUnits / 1000.0 : 0.0,
                         g_sample.fps);
            }
            /* MODIFY fails when there is no icon yet: the taskbar can be too busy right after logging in. */
            if (g_tray && !Shell_NotifyIconA(NIM_MODIFY, &g_nid))
                Shell_NotifyIconA(NIM_ADD, &g_nid);
            if (g_visible)
                InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case WM_PAINT:
        paint_hud(hwnd);
        return 0;

    case WM_HOTKEY:
        if (wp == EG_HK_TOGGLE) {
            g_visible = !g_visible;
            position_hud();
        } else if (wp == EG_HK_CORNER) {
            g_corner = (g_corner + 1) % 4;
            position_hud();
        } else if (wp == EG_HK_MODE) {
            g_compact = !g_compact;
            position_hud();
            InvalidateRect(hwnd, NULL, FALSE);
        }
        return 0;

    case EG_WM_TRAY:
        if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            show_tray_menu(hwnd);
        } else if (lp == WM_LBUTTONDBLCLK) {
            g_visible = !g_visible;
            position_hud();
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case EG_CMD_TOGGLE: g_visible = !g_visible; position_hud(); break;
        case EG_CMD_MODE:   g_compact = !g_compact; position_hud(); InvalidateRect(hwnd, NULL, FALSE); break;
        case EG_CMD_CORNER: g_corner = (g_corner + 1) % 4; position_hud(); break;
        case EG_CMD_EXIT:   DestroyWindow(hwnd); break;
        }
        return 0;

    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

/* ========================================================================= */
/* Start                                                                     */
/* ========================================================================= */

static bool std_usable(DWORD which)
{
    HANDLE h = GetStdHandle(which);
    return h != NULL && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
}

/* The windowed program has no terminal: print to a redirected output, else to the terminal it was
 * started from. Only for the modes that print, because a program that joins a terminal ends with it. */
static bool open_output(void)
{
    if (std_usable(STD_OUTPUT_HANDLE))
        return true;
    return AttachConsole(ATTACH_PARENT_PROCESS) && freopen("CONOUT$", "w", stdout) != NULL;
}

static void print_usage(void)
{
    static const char text[] =
        "Usage: emberglass-win.exe [options]    the overlay (no terminal window)\n"
        "       emberglass-cli.exe [options]    for a terminal; --cli is its default\n"
        "\n"
        "  --cli            Print all SMC/PEP/AOP/OS sensors once and exit\n"
        "  --json           Print JSON sensor snapshot once and exit\n"
        "  --watch [ms]     Live console monitor (default 1000 ms)\n"
        "  --compact        Start HUD in compact mode\n"
        "  --corner <pos>   HUD corner: tl, tr, br, bl\n"
        "  --no-etw         Disable ETW FPS counter\n"
        "  --no-tray        No icon next to the clock (Shift+F12 hides the HUD, --quit ends it)\n"
        "  --quit           Stop the running overlay\n"
        "  --help           Show this help\n";

    if (open_output())
        fputs(text, stdout);
    else
        MessageBoxA(NULL, text, "Emberglass", MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND);
}

static int quit_running(void)
{
    HWND w;

    while ((w = FindWindowA(EG_HUD_CLASS, NULL)) != NULL) {
        DWORD pid = 0, rc = WAIT_FAILED;
        HANDLE proc;

        GetWindowThreadProcessId(w, &pid);
        proc = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (PostMessageA(w, WM_CLOSE, 0, 0) && proc != NULL)
            rc = WaitForSingleObject(proc, 5000);
        if (proc != NULL)
            CloseHandle(proc);
        if (rc != WAIT_OBJECT_0)
            return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
#ifdef EG_CONSOLE
    bool cli_mode = true;
#else
    bool cli_mode = false;
#endif
    bool json_mode = false;
    bool watch_mode = false;
    DWORD watch_ms = 1000;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cli") == 0) {
            cli_mode = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            json_mode = true;
        } else if (strcmp(argv[i], "--watch") == 0) {
            watch_mode = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') {
                watch_ms = (DWORD)strtoul(argv[++i], NULL, 10);
                if (watch_ms < 200) watch_ms = 200;
            }
        } else if (strcmp(argv[i], "--compact") == 0) {
            g_compact = true;
        } else if (strcmp(argv[i], "--no-etw") == 0) {
            g_use_etw = false;
        } else if (strcmp(argv[i], "--no-tray") == 0) {
            g_tray = false;
        } else if (strcmp(argv[i], "--quit") == 0) {
            return quit_running();
        } else if (strcmp(argv[i], "--corner") == 0 && i + 1 < argc) {
            const char *c = argv[++i];
            if (strcmp(c, "tr") == 0) g_corner = 1;
            else if (strcmp(c, "br") == 0) g_corner = 2;
            else if (strcmp(c, "bl") == 0) g_corner = 3;
            else g_corner = 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        }
    }

    if ((cli_mode || json_mode || watch_mode) && !open_output())
        return 1;

    if ((cli_mode || json_mode) && !watch_mode) {
        EG_SAMPLE s;
        poll_sample(&s, false);
        Sleep(150);
        poll_sample(&s, false);
        if (json_mode) print_json(&s);
        else           print_cli(&s);
        return 0;
    }

    if (watch_mode) {
        for (;;) {
            EG_SAMPLE s;
            poll_sample(&s, false);
            printf("\033[2J\033[H");
            print_cli(&s);
            fflush(stdout);
            Sleep(watch_ms);
        }
    }

    /* GUI Overlay HUD mode: one is enough */
    HANDLE mutex = CreateMutexA(NULL, TRUE, "Local\\EmberglassOverlay");
    if (mutex != NULL && GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND w = FindWindowA(EG_HUD_CLASS, NULL);
        if (w != NULL)
            PostMessageA(w, EG_WM_SHOW, 0, 0);
        CloseHandle(mutex);
        return 0;
    }

    if (g_use_etw)
        fps_start();

    HINSTANCE hinst = GetModuleHandleA(NULL);
    WNDCLASSA wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = hud_wndproc;
    wc.hInstance = hinst;
    wc.lpszClassName = EG_HUD_CLASS;
    wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
    wc.hIcon = LoadIconA(hinst, MAKEINTRESOURCEA(IDI_APP));
    g_msg_taskbar = RegisterWindowMessageA("TaskbarCreated");
    if (!RegisterClassA(&wc))
        return 1;

    DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST |
               WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE;
    g_hwnd = CreateWindowExA(ex, EG_HUD_CLASS, "Emberglass HUD",
                             WS_POPUP, 0, 0, 350, 340, NULL, NULL, hinst, NULL);
    if (!g_hwnd)
        return 1;

    SetLayeredWindowAttributes(g_hwnd, 0, 224, LWA_ALPHA);

    g_font_title = CreateFontA(16, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, FIXED_PITCH, "Consolas");
    g_font_body  = CreateFontA(15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, FIXED_PITCH, "Consolas");
    g_font_small = CreateFontA(12, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, FIXED_PITCH, "Consolas");

    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd = g_hwnd;
    g_nid.uID = 1;
    g_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_nid.uCallbackMessage = EG_WM_TRAY;
    /* Twice the nominal size: the program is not DPI aware, the taskbar may be. */
    g_nid.hIcon = (HICON)LoadImageA(hinst, MAKEINTRESOURCEA(IDI_APP), IMAGE_ICON,
                                    2 * GetSystemMetrics(SM_CXSMICON),
                                    2 * GetSystemMetrics(SM_CYSMICON), 0);
    snprintf(g_nid.szTip, sizeof(g_nid.szTip), "Emberglass HUD");
    if (g_tray)
        Shell_NotifyIconA(NIM_ADD, &g_nid);

    RegisterHotKey(g_hwnd, EG_HK_TOGGLE, MOD_SHIFT, VK_F12);
    RegisterHotKey(g_hwnd, EG_HK_CORNER, MOD_SHIFT, VK_F11);
    RegisterHotKey(g_hwnd, EG_HK_MODE,   MOD_SHIFT, VK_F10);

    poll_sample(&g_sample, g_use_etw);
    position_hud();
    SetTimer(g_hwnd, EG_TIMER_POLL, 1000, NULL);

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    KillTimer(g_hwnd, EG_TIMER_POLL);
    UnregisterHotKey(g_hwnd, EG_HK_TOGGLE);
    UnregisterHotKey(g_hwnd, EG_HK_CORNER);
    UnregisterHotKey(g_hwnd, EG_HK_MODE);
    if (g_tray)
        Shell_NotifyIconA(NIM_DELETE, &g_nid);
    if (g_nid.hIcon)  DestroyIcon(g_nid.hIcon);
    if (g_font_title) DeleteObject(g_font_title);
    if (g_font_body)  DeleteObject(g_font_body);
    if (g_font_small) DeleteObject(g_font_small);
    if (g_use_etw)    fps_stop();
    if (g_smc_dev != INVALID_HANDLE_VALUE) CloseHandle(g_smc_dev);
    if (g_aop_dev != INVALID_HANDLE_VALUE) CloseHandle(g_aop_dev);
    if (g_pep_dev != INVALID_HANDLE_VALUE) CloseHandle(g_pep_dev);
    return 0;
}
