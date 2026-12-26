# Writes OUT, the runtime's copy of Meta's LibOVR loader shim (IN, from the Oculus PC SDK,
# which can't be kept in this repository), with the runtime's changes:
#   ovr_InitializeWithPathOverride  loads the library from a given folder first
#   ovr_ReInitialize                calls the loaded library's ovr_Initialize again
#   the library is rincast-ovr64_1.dll, not LibOVRRT64_1.dll: inside an Oculus game, the
#   Oculus bridge answers every load of that name with itself, and the runtime would end
#   up calling the bridge that is calling it
#
#   cmake -DIN=<sdk>/LibOVR/Shim/OVR_CAPIShim.c -DOUT=<file> -P patch_ovr_shim.cmake

file(READ "${IN}" text)
string(REPLACE "\r\n" "\n" text "${text}")

# Replaces exactly one occurrence, or stops: a different SDK must not build silently unpatched.
function(swap from to)
  string(FIND "${text}" "${from}" first)
  string(FIND "${text}" "${from}" last REVERSE)
  if(first EQUAL -1 OR NOT first EQUAL last)
    message(FATAL_ERROR "patch_ovr_shim: expected exactly one '${from}' in ${IN}")
  endif()
  string(REPLACE "${from}" "${to}" text "${text}")
  set(text "${text}" PARENT_SCOPE)
endfunction()

swap("    size_t libraryPathCapacity,\n    ovrResult* result) {"
     "    size_t libraryPathCapacity,\n    const wchar_t* overrideLibraryPath,\n    ovrResult* result) {")
swap("    const FilePathCharType* directoryArray[2];
    directoryArray[0] = developerDir[0] != '\\0' ? developerDir : NULL; // Developer directory
    directoryArray[1] = oculusInstallDir;
"
     "    const FilePathCharType* directoryArray[3];
    directoryArray[0] = overrideLibraryPath;
    if (!overrideLibraryPath) {
        directoryArray[1] = developerDir[0] != '\\0' ? developerDir : NULL; // Developer directory
        directoryArray[2] = oculusInstallDir;
    }
")
swap("            L\"%lsLibOVRRT%hs_%d.dll\","
     "            L\"%lsrincast-ovr%hs_%d.dll\",")
swap("static ovrResult OVR_LoadSharedLibrary(int requestedProductVersion, int requestedMajorVersion) {"
     "static ovrResult OVR_LoadSharedLibrary(int requestedProductVersion, int requestedMajorVersion, const wchar_t* overrideLibraryPath) {")
swap("      sizeof(filePath) / sizeof(filePath[0]),\n      &result);"
     "      sizeof(filePath) / sizeof(filePath[0]),\n      overrideLibraryPath,\n      &result);")
swap("OVR_PUBLIC_FUNCTION(ovrResult) ovr_Initialize(const ovrInitParams* inputParams) {"
     "OVR_PUBLIC_FUNCTION(ovrResult)\novr_InitializeWithPathOverride(const ovrInitParams* inputParams, const wchar_t* overrideLibraryPath) {")
swap("  result = OVR_LoadSharedLibrary(OVR_PRODUCT_VERSION, OVR_MAJOR_VERSION);"
     "  result = OVR_LoadSharedLibrary(OVR_PRODUCT_VERSION, OVR_MAJOR_VERSION, overrideLibraryPath);")
swap("OVR_PUBLIC_FUNCTION(void) ovr_Shutdown() {"
     "OVR_PUBLIC_FUNCTION(ovrResult) ovr_Initialize(const ovrInitParams* inputParams) {
    return ovr_InitializeWithPathOverride(inputParams, NULL);
}

OVR_PUBLIC_FUNCTION(void) ovr_Shutdown() {")
swap("OVR_PUBLIC_FUNCTION(void) ovr_GetLastErrorInfo(ovrErrorInfo* errorInfo) {"
     "OVR_PUBLIC_FUNCTION(ovrResult) ovr_ReInitialize(const ovrInitParams* inputParams) {
    if (!API.ovr_Initialize.Ptr) {
        return ovrError_NotInitialized;
    }

    return API.ovr_Initialize.Ptr(inputParams);
}

OVR_PUBLIC_FUNCTION(void) ovr_GetLastErrorInfo(ovrErrorInfo* errorInfo) {")

file(WRITE "${OUT}" "${text}")
