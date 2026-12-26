#pragma once

// RinCast XR: VDXR front-end built against the RinCast LibOVR backend
// (rincast-ovr64_1.dll next to this DLL), which forwards frames and tracking to
// the RinCast Streamer through the shared-memory VR bridge.
#define RUNTIME_PRETTY_NAME "RinCast XR"
#define BACKEND_PRETTY_NAME "RinCast"
#define REG_PREFIX "RinCast-OpenXR"
#define LOG_FOLDER L"RinCast-OpenXR"

#define HAS_INVISIBLE_MODE
#define HAS_CYLINDER_LAYERS

// The streamer encodes color only.
#define IGNORE_DEPTH_SUBMISSION
