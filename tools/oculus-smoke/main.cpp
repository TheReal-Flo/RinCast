// oculus-smoke: a minimal Oculus PC SDK (LibOVR) program, for testing the Oculus bridge without
// a game. It loads the Oculus runtime the way games do, opens a session, and prints what the
// headset reports and where the head is for a few seconds.
//
//   oculus\rincast-oculus-launch.exe oculus-smoke.exe [seconds]
//
// Started on its own it reports that no Oculus runtime is installed (unless Meta's is). Its
// output also goes to oculus-smoke.log next to it, because the launcher shows no console.

#include <windows.h>

#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "OVR_CAPI.h"

static FILE* g_log = nullptr;

static void Say(const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    printf("%s\n", line);
    if (g_log) {
        fprintf(g_log, "%s\n", line);
        fflush(g_log);
    }
}

static int Fail(const char* what, ovrResult result) {
    ovrErrorInfo info{};
    ovr_GetLastErrorInfo(&info);
    Say("%s failed: %d %s", what, result, info.ErrorString);
    return 1;
}

int main(int argc, char** argv) {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring log = self;
    log.replace(log.rfind(L'.'), std::wstring::npos, L".log");
    _wfopen_s(&g_log, log.c_str(), L"w");
    const int seconds = argc > 1 ? atoi(argv[1]) : 3;

    ovrInitParams params{};
    params.Flags = ovrInit_RequestVersion;
    params.RequestedMinorVersion = OVR_MINOR_VERSION;
    ovrResult result = ovr_Initialize(&params);
    if (OVR_FAILURE(result)) return Fail("ovr_Initialize", result);
    Say("Oculus runtime: %s", ovr_GetVersionString());

    ovrSession session = nullptr;
    ovrGraphicsLuid luid{};
    result = ovr_Create(&session, &luid);
    if (OVR_FAILURE(result)) {
        const int code = Fail("ovr_Create", result);
        ovr_Shutdown();
        return code;
    }
    const ovrHmdDesc hmd = ovr_GetHmdDesc(session);
    Say("Headset: %s by %s, %dx%d at %.0f Hz", hmd.ProductName, hmd.Manufacturer, hmd.Resolution.w, hmd.Resolution.h,
        hmd.DisplayRefreshRate);
    const ovrSizei eye = ovr_GetFovTextureSize(session, ovrEye_Left, hmd.DefaultEyeFov[ovrEye_Left], 1.0f);
    Say("Recommended eye texture: %dx%d", eye.w, eye.h);

    for (int i = 0; i < seconds * 2; i++) {
        const ovrTrackingState state = ovr_GetTrackingState(session, ovr_GetTimeInSeconds(), ovrFalse);
        const ovrVector3f p = state.HeadPose.ThePose.Position;
        ovrInputState input{};
        ovr_GetInputState(session, ovrControllerType_Touch, &input);
        Say("head %.2f %.2f %.2f (status 0x%x), controllers 0x%x, buttons 0x%x", p.x, p.y, p.z, state.StatusFlags,
            ovr_GetConnectedControllerTypes(session), input.Buttons);
        Sleep(500);
    }

    ovr_Destroy(session);
    ovr_Shutdown();
    Say("Done");
    return 0;
}
