// MIT License
//
// Copyright(c) 2025-2026 Matthieu Bucchianeri (OVRNull, the original backend)
// Copyright(c) 2026 RinCast (RinCast bridge driver)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

// RinCast LibOVR backend driver.
//
// VDXR (the OpenXR front-end) talks LibOVR to this DLL. Instead of a real
// headset we use the RinCast VR bridge: tracking/buttons come from the
// streamed headset, and every submitted frame is composited (projection + quad
// layers) into one of the streamer's shared side-by-side textures.

#include "pch.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>

#include <algorithm>

#include "constantsbuffer.h"
#include "log.h"
#include "driver.h"
#include "layer_blit.h"
#include "utils.h"
#include "vr_bridge.h"

#include "ReprojectVS.h"
#include "ReprojectPS.h"

#pragma comment(lib, "d3dcompiler.lib")

using namespace ovrnull::driver;
using namespace ovrnull::log;
using namespace ovrnull::utils;

namespace {

    // Resizing a game's picture that has the stream's field of view but another size, in the two
    // steps of layer_blit.h. On gamma-encoded values, as there: a game's picture may be linear
    // here (sRGB and float textures), and a Lanczos filter rings visibly on those.
    // edge.z: the picture is linear.
    const char* k_ResizeShader = R"(
float3 ToGamma(float3 c) { return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(max(c, 1e-7), 1 / 2.4) - 0.055; }
float3 ToLinear(float3 c) { return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float4 Resize(V i, bool encode) {
    float w, h;
    tex.GetDimensions(w, h);
    const float size = dot(float2(w, h), filter.xy);
    const float at = dot(i.uv, filter.xy) * size;
    const int radius = min(8, int(ceil(3 * filter.z)));
    const float first = floor(at - 0.5) - radius + 1.5;
    float4 sum = 0;
    float weights = 0;
    for (int k = 0; k < 2 * radius; k++) {
        const float p = first + k;
        const float weight = Lanczos((p - at) / filter.z, 3);
        const float along = clamp(p / size, edge.x, edge.y);
        float4 c = tex.SampleLevel(samp, i.uv * (1 - filter.xy) + along * filter.xy, 0);
        if (encode) c = float4(ToGamma(saturate(c.rgb)), c.a);
        sum += c * weight;
        weights += weight;
    }
    return sum / weights;
}
float4 psAcross(V i) : SV_Target { return Resize(i, edge.z > 0); }
float4 psDown(V i) : SV_Target {
    float4 c = saturate(Resize(i, false));
    if (edge.z > 0) c.rgb = ToLinear(c.rgb);
    return float4(c.rgb * c.a, c.a);  // as PreMultiplyAlpha in ReprojectPS.hlsl
}
)";
    struct ResizeConstants {  // cbuffer Layer in layer_blit.h
        float rect[4], filter[4], edge[4];
    };

    // Quad layers: corners are projected on the CPU, the shader just samples.
    const char* k_QuadShader = R"(
cbuffer cb : register(b0) { float4 corners[4]; float4 uvRect; };
Texture2D tex : register(t0);
SamplerState samp : register(s0);
struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    V o;
    o.pos = corners[id];
    float2 c = float2(id & 1, id >> 1);
    o.uv = uvRect.xy + c * uvRect.zw;
    return o;
}
float4 ps(V i) : SV_Target {
    float4 c = tex.Sample(samp, i.uv);
    return float4(c.rgb * c.a, c.a);
}
)";

    struct QuadConstants {
        float corners[4][4];
        float uvRect[4];
    };

    // VDXR derives the OpenXR grip pose from the LibOVR controller pose with a
    // calibrated offset (see rebindControllerActions). Our headset reports
    // OpenXR grip poses, so we apply the inverse here.
    OVR::Posef GripToOvr(int side) {
        const OVR::Posef ovrPose(OVR::Quatf(-0.674230993f, -0.198653698f, -0.616646290f, 0.354537159f),
                                 OVR::Vector3f(0.749186218f, 0.800360203f, 0.057806406f));
        const OVR::Posef oculusGripPose(OVR::Quatf(-0.406630576f, -0.480359077f, -0.434706628f, 0.644155979f),
                                        OVR::Vector3f(0.755659044f, 0.849373817f, 0.065275185f));
        // XrMath Multiply(a, b) == OVR b * a.
        OVR::Posef gripLocal = ovrPose.Inverted() * oculusGripPose;
        if (side == 1) {
            gripLocal.Translation.x = -gripLocal.Translation.x;
            gripLocal.Rotation.y = -gripLocal.Rotation.y;
            gripLocal.Rotation.z = -gripLocal.Rotation.z;
        }
        return gripLocal.Inverted();
    }

    class RinCastDriver : public IDriver {
      private:
        static constexpr size_t k_SwapchainLength = 3;
        struct Swapchain {
            ComPtr<ID3D11Texture2D> textures[k_SwapchainLength];
            ComPtr<ID3D11ShaderResourceView> SRVs[k_SwapchainLength];
            ComPtr<ID3D11RenderTargetView> RTVs[k_SwapchainLength];
            ovrTextureSwapChainDesc desc{};
            uint32_t lastCommittedIndex{0};
            bool srgb{false};
        };

      public:
        RinCastDriver() {
            TraceLocalActivity(local);
            TraceLoggingWriteStart(local, "RinCastDriver_Ctor");

            m_bridge.Open();
            rcvr::DisplayConfig cfg{};
            if (m_bridge.shared()) {
                cfg = m_bridge.shared()->config;
            }
            if (cfg.eyeWidth == 0) {
                // No headset has ever connected: plausible Quest 3 defaults.
                cfg.eyeWidth = 2016;
                cfg.eyeHeight = 2112;
                cfg.refreshRate = 90.f;
                cfg.ipd = 0.063f;
                const float fov[2][4] = {{1.376f, 0.839f, 0.966f, 1.191f}, {0.839f, 1.376f, 0.966f, 1.191f}};
                memcpy(cfg.fovTan, fov, sizeof(fov));
                ComPtr<IDXGIFactory6> factory;
                CreateDXGIFactory2(0, IID_PPV_ARGS(factory.ReleaseAndGetAddressOf()));
                ComPtr<IDXGIAdapter1> adapter;
                factory->EnumAdapterByGpuPreference(
                    0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(adapter.ReleaseAndGetAddressOf()));
                DXGI_ADAPTER_DESC1 desc;
                adapter->GetDesc1(&desc);
                cfg.adapterLuid = desc.AdapterLuid;
            }
            m_config = cfg;
            m_adapterLuid = cfg.adapterLuid;
            m_displayRate = cfg.refreshRate > 1.f ? cfg.refreshRate : 90.f;
            m_photonsTime = 0.f;
            for (int eye = 0; eye < 2; eye++) {
                m_eyeFov[eye].LeftTan = cfg.fovTan[eye][0];
                m_eyeFov[eye].RightTan = cfg.fovTan[eye][1];
                m_eyeFov[eye].UpTan = cfg.fovTan[eye][2];
                m_eyeFov[eye].DownTan = cfg.fovTan[eye][3];
            }
            m_eyePose[ovrEye_Left] = OVR::Posef::Identity();
            m_eyePose[ovrEye_Right] = OVR::Posef::Identity();
            m_eyePose[ovrEye_Left].Position.x = -cfg.ipd / 2;
            m_eyePose[ovrEye_Right].Position.x = cfg.ipd / 2;
            m_recommendedResolution = {int(cfg.eyeWidth), int(cfg.eyeHeight)};
            m_controllerButtons.ControllerType = ovrControllerType_Touch;
            m_gripToOvr[0] = GripToOvr(0);
            m_gripToOvr[1] = GripToOvr(1);

            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            m_nextFramePredictedDisplayTime = QpcToOvrTime(now);

            // Report the running application to the streamer.
            if (m_bridge.shared()) {
                char exe[MAX_PATH];
                GetModuleFileNameA(nullptr, exe, MAX_PATH);
                const char* name = strrchr(exe, '\\');
                strncpy_s(m_bridge.shared()->applicationName, name ? name + 1 : exe, _TRUNCATE);
                if (char* dot = strrchr(m_bridge.shared()->applicationName, '.')) *dot = 0;
            }

            TraceLoggingWriteStop(local, "RinCastDriver_Ctor");
        }

        ~RinCastDriver() override {
            if (m_serverThread.joinable()) {
                m_terminateServerThread = true;
                m_serverThread.join();
            }
            while (!m_swapchains.empty()) {
                delete (Swapchain*)*m_swapchains.begin();
                m_swapchains.erase(m_swapchains.begin());
            }
            if (m_bridge.shared() && m_bridge.shared()->producerKind == LONG(rcvr::ProducerKind::OpenXR)) {
                m_bridge.shared()->producerKind = LONG(rcvr::ProducerKind::None);
            }
        }

        void SetSubmissionDevice(ID3D11Device* device) override {
            if (m_submissionDevice) {
                return;
            }
            m_submissionDevice = device;
            m_submissionDevice->GetImmediateContext(m_submissionContext.ReleaseAndGetAddressOf());
            winrt::check_hresult(m_submissionDevice->CreateVertexShader(
                k_ReprojectVS, sizeof(k_ReprojectVS), nullptr, m_reprojectVS.ReleaseAndGetAddressOf()));
            winrt::check_hresult(m_submissionDevice->CreatePixelShader(
                k_ReprojectPS, sizeof(k_ReprojectPS), nullptr, m_reprojectPS.ReleaseAndGetAddressOf()));
            {
                ComPtr<ID3DBlob> vs, ps, err;
                D3DCompile(k_QuadShader, strlen(k_QuadShader), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, &err);
                D3DCompile(k_QuadShader, strlen(k_QuadShader), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &ps, &err);
                if (vs && ps) {
                    m_submissionDevice->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr,
                                                           m_quadVS.ReleaseAndGetAddressOf());
                    m_submissionDevice->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr,
                                                          m_quadPS.ReleaseAndGetAddressOf());
                }
            }
            {
                const std::string source = std::string(rcvr::kLayerBlitShader) + k_ResizeShader;
                ComPtr<ID3DBlob> vs, across, down, err;
                D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vs, &err);
                D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "psAcross", "ps_5_0", 0, 0, &across, &err);
                D3DCompile(source.data(), source.size(), nullptr, nullptr, nullptr, "psDown", "ps_5_0", 0, 0, &down, &err);
                D3D11_BUFFER_DESC desc{};
                desc.ByteWidth = sizeof(ResizeConstants);
                desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                // Without them the reprojection shader does it, softer.
                if (vs && across && down &&
                    SUCCEEDED(m_submissionDevice->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr,
                                                                     m_resizeVS.ReleaseAndGetAddressOf())) &&
                    SUCCEEDED(m_submissionDevice->CreatePixelShader(across->GetBufferPointer(), across->GetBufferSize(),
                                                                    nullptr, m_acrossPS.ReleaseAndGetAddressOf())) &&
                    SUCCEEDED(m_submissionDevice->CreatePixelShader(down->GetBufferPointer(), down->GetBufferSize(),
                                                                    nullptr, m_downPS.ReleaseAndGetAddressOf()))) {
                    m_submissionDevice->CreateBuffer(&desc, nullptr, m_resizeConstants.ReleaseAndGetAddressOf());
                }
            }
            {
                D3D11_BUFFER_DESC desc{};
                desc.ByteWidth = ((sizeof(ConstantsBuffer) + 15) / 16) * 16;
                desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
                desc.Usage = D3D11_USAGE_DYNAMIC;
                desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
                winrt::check_hresult(
                    m_submissionDevice->CreateBuffer(&desc, nullptr, m_constantsBuffer.ReleaseAndGetAddressOf()));
                desc.ByteWidth = ((sizeof(QuadConstants) + 15) / 16) * 16;
                winrt::check_hresult(
                    m_submissionDevice->CreateBuffer(&desc, nullptr, m_quadConstants.ReleaseAndGetAddressOf()));
            }
            {
                D3D11_DEPTH_STENCIL_DESC desc{};
                winrt::check_hresult(
                    m_submissionDevice->CreateDepthStencilState(&desc, m_noDepthTestState.ReleaseAndGetAddressOf()));
            }
            {
                D3D11_BLEND_DESC desc{};
                desc.RenderTarget[0].BlendEnable = TRUE;
                desc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
                desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
                desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
                desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
                desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
                desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
                desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
                winrt::check_hresult(m_submissionDevice->CreateBlendState(&desc, m_blendState.ReleaseAndGetAddressOf()));
            }
            {
                D3D11_SAMPLER_DESC desc{};
                desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
                desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
                desc.MaxAnisotropy = 1;
                desc.MinLOD = D3D11_MIP_LOD_BIAS_MIN;
                desc.MaxLOD = D3D11_MIP_LOD_BIAS_MAX;
                winrt::check_hresult(
                    m_submissionDevice->CreateSamplerState(&desc, m_linearSampler.ReleaseAndGetAddressOf()));
            }
            {
                D3D11_RASTERIZER_DESC desc{};
                desc.FillMode = D3D11_FILL_SOLID;
                desc.CullMode = D3D11_CULL_NONE;
                desc.DepthClipEnable = TRUE;
                m_submissionDevice->CreateRasterizerState(&desc, m_rasterizer.ReleaseAndGetAddressOf());
            }

            // Synthetic vsync at the headset's refresh rate.
            m_terminateServerThread = false;
            m_serverThread = std::thread([&]() {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
                timeBeginPeriod(1);
                const LONGLONG ticksToWait = (LONGLONG)(g_qpcFrequency.QuadPart / m_displayRate);
                LARGE_INTEGER next;
                QueryPerformanceCounter(&next);
                while (!m_terminateServerThread) {
                    next.QuadPart += ticksToWait;
                    const LONGLONG coarseBufferTicks = (1500 * g_qpcFrequency.QuadPart) / 1000000;
                    LARGE_INTEGER currentTime;
                    while (true) {
                        QueryPerformanceCounter(&currentTime);
                        if (next.QuadPart - currentTime.QuadPart <= coarseBufferTicks) break;
                        Sleep(1);
                    }
                    while (true) {
                        QueryPerformanceCounter(&currentTime);
                        if (currentTime.QuadPart >= next.QuadPart) break;
                        _mm_pause();
                    }
                    if (currentTime.QuadPart - next.QuadPart > ticksToWait) next = currentTime;  // fell behind

                    std::unique_lock lock(m_frameMutex);
                    m_nextFramePredictedDisplayTime = QpcToOvrTime(currentTime) + (1.0 / m_displayRate) + LatencySeconds();
                    m_lastSignaledVsync++;
                    m_frameVsync.notify_all();
                }
                timeEndPeriod(1);
            });
        }

        void* CreateSwapchain(const ovrTextureSwapChainDesc& ovrDesc) override {
            const DXGI_FORMAT format = ToDxgiTextureFormat(ovrDesc.Format);
            const bool isDepthSwapchain = (ovrDesc.BindFlags & ovrTextureBind_DX_DepthStencil) || IsDepthFormat(format);

            D3D11_TEXTURE2D_DESC desc{};
            desc.Format = format;
            if ((ovrDesc.MiscFlags & ovrTextureMisc_DX_Typeless) || isDepthSwapchain) {
                desc.Format = GetTypelessFormat(desc.Format);
            }
            desc.Width = ovrDesc.Width;
            desc.Height = ovrDesc.Height;
            desc.SampleDesc.Count = ovrDesc.SampleCount;
            desc.MipLevels = ovrDesc.MipLevels;
            desc.ArraySize = ovrDesc.ArraySize;
            desc.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
            if (ovrDesc.BindFlags & ovrTextureBind_DX_RenderTarget) desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
            if (ovrDesc.BindFlags & ovrTextureBind_DX_UnorderedAccess) desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
            if (ovrDesc.BindFlags & ovrTextureBind_DX_DepthStencil) desc.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
            desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
            if (ovrDesc.Type == ovrTexture_Cube) desc.MiscFlags |= D3D11_RESOURCE_MISC_TEXTURECUBE;
            if (ovrDesc.MiscFlags & ovrTextureMisc_AllowGenerateMips) desc.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;

            Swapchain* swapchain = new Swapchain;
            swapchain->desc = ovrDesc;
            // Holds linear values, to be encoded for the stream: sRGB textures (decoded when sampled)
            // and float ones. Those were copied as they are, which made such games far too dark.
            swapchain->srgb = format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                              format == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB || format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
                              format == DXGI_FORMAT_R11G11B10_FLOAT;

            for (size_t i = 0; i < (ovrDesc.StaticImage ? 1 : k_SwapchainLength); i++) {
                winrt::check_hresult(
                    m_submissionDevice->CreateTexture2D(&desc, nullptr, swapchain->textures[i].ReleaseAndGetAddressOf()));
                if (!isDepthSwapchain) {
                    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
                    srvDesc.ViewDimension =
                        ovrDesc.ArraySize > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DARRAY : D3D11_SRV_DIMENSION_TEXTURE2D;
                    srvDesc.Format = format;
                    if (ovrDesc.ArraySize > 1) {
                        srvDesc.Texture2DArray.MipLevels = UINT(-1);
                        srvDesc.Texture2DArray.ArraySize = 1;
                    } else {
                        srvDesc.Texture2D.MipLevels = UINT(-1);
                    }
                    if (ovrDesc.SampleCount <= 1 && ovrDesc.Type != ovrTexture_Cube) {
                        winrt::check_hresult(m_submissionDevice->CreateShaderResourceView(
                            swapchain->textures[i].Get(), &srvDesc, swapchain->SRVs[i].ReleaseAndGetAddressOf()));
                    }
                }
            }
            std::unique_lock lock(m_swapchainMutex);
            m_swapchains.insert(swapchain);
            return swapchain;
        }

        void DestroySwapchain(void* swapchain) override {
            std::unique_lock lock(m_swapchainMutex);
            if (m_swapchains.erase(swapchain)) {
                delete (Swapchain*)swapchain;
            }
        }

        ovrTextureSwapChainDesc GetSwapchainDesc(void* swapchain) const override {
            std::shared_lock lock(m_swapchainMutex);
            return m_swapchains.count(swapchain) ? ((Swapchain*)swapchain)->desc : ovrTextureSwapChainDesc{};
        }

        ID3D11Texture2D* GetSwapchainImage(void* swapchain, int index) const override {
            std::shared_lock lock(m_swapchainMutex);
            if (!m_swapchains.count(swapchain)) return nullptr;
            Swapchain* s = (Swapchain*)swapchain;
            return index < (!s->desc.StaticImage ? (int)k_SwapchainLength : 1) ? s->textures[index].Get() : nullptr;
        }

        int GetSwapchainImageIndex(void* swapchain) const override {
            std::shared_lock lock(m_swapchainMutex);
            if (!m_swapchains.count(swapchain)) return -1;
            Swapchain* s = (Swapchain*)swapchain;
            return s->lastCommittedIndex == 0 ? (!s->desc.StaticImage ? (int)(k_SwapchainLength - 1) : 0)
                                              : (int)(s->lastCommittedIndex - 1);
        }

        bool CommitSwapchainImage(void* swapchain) const override {
            std::shared_lock lock(m_swapchainMutex);
            if (!m_swapchains.count(swapchain)) return false;
            Swapchain* s = (Swapchain*)swapchain;
            s->lastCommittedIndex++;
            if (s->lastCommittedIndex >= (!s->desc.StaticImage ? k_SwapchainLength : 1)) s->lastCommittedIndex = 0;
            return true;
        }

        void SetMirrorTexture(void*) override {
            // The headset is the mirror.
        }

        double GetPredictedDisplayTime(long long frameIndex) const override {
            if (frameIndex <= m_lastWaitedFrame) return m_nextFramePredictedDisplayTime;
            return m_nextFramePredictedDisplayTime + (frameIndex - m_lastWaitedFrame) * (1.0 / m_displayRate);
        }

        void WaitForVsync(long long frameIndex) override {
            long long lastSignaledVsync;
            {
                std::unique_lock lock(m_frameMutex);
                if (frameIndex <= m_lastWaitedFrame) return;
                lastSignaledVsync = m_lastSignaledVsync;
            }
            // When the encoder can't keep up with the refresh rate: not before the streamer has
            // taken the last frame, which would only be replaced otherwise (see Untaken). A frame
            // that is late by then goes on without waiting for another vsync.
            const bool held = WaitForStreamer();
            std::unique_lock lock(m_frameMutex);
            if (!held || m_lastSignaledVsync == lastSignaledVsync) {
                using namespace std::chrono_literals;
                m_frameVsync.wait_for(lock, 100ms, [&]() { return m_lastSignaledVsync > lastSignaledVsync; });
            }
            m_lastWaitedFrame = frameIndex;
        }

        // Until the streamer has taken the frame submitted last; false if it didn't need waiting
        // for. A streamer that doesn't take frames stops the holding for a few seconds.
        bool WaitForStreamer() {
            const int slot = m_heldSlot.exchange(-1);
            if (slot < 0 || !m_bridge.Streaming() || rcvr::QpcNowNs() < m_holdOffUntilNs) return false;
            const uint64_t frame = m_heldFrame;
            if (!m_bridge.Untaken(slot, frame)) return false;
            const int64_t period = int64_t(1e9 / m_displayRate);
            if (!m_bridge.WaitTaken(slot, frame, std::max<int64_t>(3 * period, 40'000'000))) {
                m_holdOffUntilNs = rcvr::QpcNowNs() + 3'000'000'000LL;
                TraceLoggingWrite(g_traceProvider, "RinCastDriver_StreamerNotTakingFrames");
            }
            return true;
        }

        bool SubmitFrame(const std::vector<const ovrLayerHeader*>& layers) override {
            TraceLocalActivity(local);
            TraceLoggingWriteStart(local, "RinCastDriver_SubmitFrame");

            if (!m_bridge.shared() && !m_bridge.Open()) {
                return true;
            }
            rcvr::Shared* shared = m_bridge.shared();
            InterlockedExchange64(&shared->producerHeartbeatNs, rcvr::QpcNowNs());
            shared->producerKind = LONG(rcvr::ProducerKind::OpenXR);
            shared->producerPid = LONG(GetCurrentProcessId());

            const int slot = m_bridge.AcquireSlot();
            if (slot < 0) {
                return true;
            }
            ComPtr<ID3D11Texture2D> target = OpenSlot(slot);
            if (!target) {
                m_bridge.AbandonSlot(slot);
                return true;
            }
            ComPtr<IDXGIKeyedMutex> mutex;
            target.As(&mutex);
            if (mutex && !rcvr::AcquireKeyed(mutex.Get(), 50)) {
                m_bridge.AbandonSlot(slot);
                return true;
            }

            D3D11_TEXTURE2D_DESC targetDesc;
            target->GetDesc(&targetDesc);

            // Pick the render target encoding from the first projection layer.
            bool srgb = true;
            ovrPosef renderPose[2]{OVR::Posef::Identity(), OVR::Posef::Identity()};
            bool haveRenderPose = false;
            {
                std::shared_lock lock(m_swapchainMutex);
                for (const ovrLayerHeader* header : layers) {
                    const ovrLayer_Union* layer = (const ovrLayer_Union*)header;
                    if (layer && (layer->Header.Type == ovrLayerType_EyeFov || layer->Header.Type == ovrLayerType_EyeFovDepth)) {
                        if (m_swapchains.count(layer->EyeFov.ColorTexture[0])) {
                            srgb = ((Swapchain*)layer->EyeFov.ColorTexture[0])->srgb;
                        }
                        renderPose[0] = layer->EyeFov.RenderPose[0];
                        renderPose[1] = layer->EyeFov.RenderPose[1];
                        haveRenderPose = true;
                        break;
                    }
                }
            }
            ComPtr<ID3D11RenderTargetView> rtv;
            {
                D3D11_RENDER_TARGET_VIEW_DESC desc{};
                desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
                desc.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
                m_submissionDevice->CreateRenderTargetView(target.Get(), &desc, rtv.ReleaseAndGetAddressOf());
            }
            const float clearColor[] = {0.f, 0.f, 0.f, 1.f};
            m_submissionContext->ClearRenderTargetView(rtv.Get(), clearColor);

            m_submissionContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            m_submissionContext->IASetInputLayout(nullptr);
            m_submissionContext->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
            m_submissionContext->PSSetSamplers(0, 1, m_linearSampler.GetAddressOf());
            m_submissionContext->OMSetDepthStencilState(m_noDepthTestState.Get(), 0xff);
            m_submissionContext->OMSetBlendState(m_blendState.Get(), nullptr, 0xffffffff);
            m_submissionContext->RSSetState(m_rasterizer.Get());

            const float eyeWidth = targetDesc.Width / 2.f;
            const float eyeHeight = (float)targetDesc.Height;
            {
                std::shared_lock lock(m_swapchainMutex);
                for (const ovrLayerHeader* layerHeader : layers) {
                    const ovrLayer_Union* layer = (const ovrLayer_Union*)layerHeader;
                    if (!layer) continue;

                    if (layer->Header.Type == ovrLayerType_EyeFov || layer->Header.Type == ovrLayerType_EyeFovDepth) {
                        const auto eyeFov = &layer->EyeFov;
                        m_submissionContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

                        ConstantsBuffer constants{};
                        constants.flipY = layer->Header.Flags & ovrLayerFlag_TextureOriginAtBottomLeft;
                        for (uint32_t eye = 0; eye < ovrEye_Count; eye++) {
                            const auto baseProjection = LoadOvrProjection(m_eyeFov[eye], 0.01f, 1000.f);
                            const auto projection = LoadOvrProjection(eyeFov->Fov[eye], 0.01f, 1000.f);
                            DirectX::XMStoreFloat4x4(
                                &constants.reprojectionMatrix,
                                DirectX::XMMatrixTranspose(DirectX::XMMatrixInverse(nullptr, baseProjection) * projection));

                            const auto swapchain = eye == 0 || !eyeFov->ColorTexture[eye] ? eyeFov->ColorTexture[0]
                                                                                          : eyeFov->ColorTexture[eye];
                            if (!m_swapchains.count(swapchain)) continue;
                            Swapchain* s = (Swapchain*)swapchain;
                            if (!s->SRVs[s->lastCommittedIndex]) continue;
                            if (DrawResized(*s, eyeFov->Viewport[eye], eyeFov->Fov[eye], m_eyeFov[eye], constants.flipY,
                                            rtv.Get(), {eye * eyeWidth, 0, eyeWidth, eyeHeight, 0, 1})) {
                                continue;
                            }
                            m_submissionContext->VSSetShader(m_reprojectVS.Get(), nullptr, 0);
                            m_submissionContext->PSSetShader(m_reprojectPS.Get(), nullptr, 0);
                            m_submissionContext->VSSetConstantBuffers(0, 1, m_constantsBuffer.GetAddressOf());
                            m_submissionContext->PSSetConstantBuffers(0, 1, m_constantsBuffer.GetAddressOf());

                            constants.imageRectNormalized.offset = {(float)eyeFov->Viewport[eye].Pos.x / s->desc.Width,
                                                                    (float)eyeFov->Viewport[eye].Pos.y / s->desc.Height};
                            constants.imageRectNormalized.extent = {(float)eyeFov->Viewport[eye].Size.w / s->desc.Width,
                                                                    (float)eyeFov->Viewport[eye].Size.h / s->desc.Height};
                            D3D11_MAPPED_SUBRESOURCE mapped;
                            winrt::check_hresult(m_submissionContext->Map(
                                m_constantsBuffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
                            memcpy(mapped.pData, &constants, sizeof(constants));
                            m_submissionContext->Unmap(m_constantsBuffer.Get(), 0);

                            D3D11_VIEWPORT viewport{eye * eyeWidth, 0, eyeWidth, eyeHeight, 0, 1};
                            m_submissionContext->RSSetViewports(1, &viewport);
                            m_submissionContext->PSSetShaderResources(0, 1, s->SRVs[s->lastCommittedIndex].GetAddressOf());
                            m_submissionContext->Draw(3, 0);
                        }
                    } else if (layer->Header.Type == ovrLayerType_Quad && m_quadVS && m_quadPS) {
                        DrawQuad(layer->Quad, haveRenderPose ? renderPose : nullptr, eyeWidth, eyeHeight);
                    }
                }
            }
            {
                ID3D11RenderTargetView* nullRTV[] = {nullptr};
                m_submissionContext->OMSetRenderTargets(1, nullRTV, nullptr);
                ID3D11ShaderResourceView* nullSRV[] = {nullptr};
                m_submissionContext->PSSetShaderResources(0, 1, nullSRV);
            }
            if (mutex) mutex->ReleaseSync(0);
            m_submissionContext->Flush();

            // Frame metadata: the head pose this frame was rendered with.
            rcvr::FrameSlot& fs = shared->slots[slot];
            fs.frameIndex = ++m_frameIndex;
            {
                std::shared_lock lock(m_hmdPoseMutex);
                fs.trackingSequence = m_lastTracking.sequence;
                fs.headsetTargetNs = m_lastTracking.headsetTargetNs;
                const OVR::Posef head = haveRenderPose ? HeadFromEyes(renderPose) : OVR::Posef(m_hmdPose.ThePose);
                fs.renderPose.orientation[0] = head.Rotation.x;
                fs.renderPose.orientation[1] = head.Rotation.y;
                fs.renderPose.orientation[2] = head.Rotation.z;
                fs.renderPose.orientation[3] = head.Rotation.w;
                fs.renderPose.position[0] = head.Translation.x;
                fs.renderPose.position[1] = head.Translation.y;
                fs.renderPose.position[2] = head.Translation.z;
            }
            fs.submitPcNs = rcvr::QpcNowNs();
            memcpy(fs.fovTan, m_config.fovTan, sizeof(fs.fovTan));
            m_bridge.PublishSlot(slot);
            m_heldFrame = fs.frameIndex;
            m_heldSlot = slot;

            TraceLoggingWriteStop(local, "RinCastDriver_SubmitFrame");
            return true;
        }

        std::string GetManufacturerName() const override {
            return "RinCast";
        }

        std::string GetModelNumber() const override {
            return m_config.headsetModel[0] ? std::string(m_config.headsetModel) : "Quest";
        }

        LUID GetAdapterLuid() const override {
            return m_adapterLuid;
        }

        float GetDisplayRate() const override {
            return m_displayRate;
        }

        ovrSizei GetRecommendedResolution() const override {
            return m_recommendedResolution;
        }

        ovrFovPort GetEyeFov(ovrEyeType eye) const override {
            return m_eyeFov[eye];
        }

        ovrPosef GetEyePose(ovrEyeType eye) const override {
            return m_eyePose[eye];
        }

        void SetStageTracking(bool useStage) override {
            m_useStageTracking = useStage;
        }

        bool IsStageTracking() const override {
            return m_useStageTracking;
        }

        float GetEyeHeight() const override {
            return OVR_DEFAULT_EYE_HEIGHT;
        }

        bool IsAswActive() const override {
            return false;
        }

        ovrPoseStatef GetHmdPose(double absTime) const override {
            const_cast<RinCastDriver*>(this)->RefreshTracking();
            ovrPoseStatef latched;
            {
                std::shared_lock lock(m_hmdPoseMutex);
                latched = m_hmdPose;
            }
            return PropagatePose(latched, absTime);
        }

        bool HasController(ovrHandType side) const override {
            const_cast<RinCastDriver*>(this)->RefreshTracking();
            std::shared_lock lock(m_controllerMutex);
            return m_controllerSides & (1 << side);
        }

        ovrPoseStatef GetControllerPose(ovrHandType side, double absTime) const override {
            const_cast<RinCastDriver*>(this)->RefreshTracking();
            ovrPoseStatef latched;
            {
                std::shared_lock lock(m_controllerMutex);
                latched = m_controllerPose[side];
            }
            return PropagatePose(latched, absTime);
        }

        ovrInputState GetControllerButtons() const override {
            const_cast<RinCastDriver*>(this)->RefreshTracking();
            std::shared_lock lock(m_controllerMutex);
            ovrInputState inputState = m_controllerButtons;
            for (uint32_t side = 0; side < ovrHand_Count; side++) {
                inputState.IndexTrigger[side] = inputState.IndexTriggerNoDeadzone[side] = inputState.IndexTriggerRaw[side];
                inputState.HandTrigger[side] = inputState.HandTriggerNoDeadzone[side] = inputState.HandTriggerRaw[side];
                inputState.Thumbstick[side] = inputState.ThumbstickNoDeadzone[side] = inputState.ThumbstickRaw[side];
            }
            return inputState;
        }

        void SetControllerVibration(ovrHandType side, float frequency, float amplitude) override {
            // LibOVR vibration lasts until changed; VDXR refreshes it while an
            // XR haptic action is active, so short pulses track it closely.
            if (amplitude > 0.f || m_lastVibration[side] > 0.f) {
                m_bridge.PushHaptic(uint32_t(side), amplitude > 0.f ? 0.1f : 0.f, frequency > 0.f ? frequency * 320.f : 160.f,
                                    amplitude);
            }
            m_lastVibration[side] = amplitude;
        }

      private:
        static double LatencySeconds() {
            return 0.0;
        }

        ComPtr<ID3D11Texture2D> OpenSlot(int slot) {
            rcvr::Shared* shared = m_bridge.shared();
            if (m_slotGeneration != shared->configGeneration) {
                for (auto& t : m_slots) t.Reset();
                m_slotGeneration = shared->configGeneration;
            }
            if (!m_slots[slot]) {
                ComPtr<ID3D11Device1> device1;
                if (FAILED(m_submissionDevice.As(&device1))) return nullptr;
                if (FAILED(device1->OpenSharedResourceByName(shared->textureNames[slot],
                                                             DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                             IID_PPV_ARGS(m_slots[slot].ReleaseAndGetAddressOf())))) {
                    return nullptr;
                }
            }
            return m_slots[slot];
        }

        static OVR::Posef HeadFromEyes(const ovrPosef eyes[2]) {
            OVR::Posef head(eyes[0]);
            head.Translation = (OVR::Vector3f(eyes[0].Position) + OVR::Vector3f(eyes[1].Position)) * 0.5f;
            return head;
        }

        // Resizes an eye's picture into `viewport` with a Lanczos filter, when that is all there is
        // to do: the game drew the stream's field of view at another size (1.7 dB closer than the
        // reprojection shader at 122%). False when it isn't: the same size, another field of view.
        bool DrawResized(const Swapchain& s, const ovrRecti& part, const ovrFovPort& fov, const ovrFovPort& target, bool flipY,
                         ID3D11RenderTargetView* rtv, const D3D11_VIEWPORT& viewport) {
            const auto same = [](float a, float b) { return std::fabs(a - b) < 1e-3f; };
            if (!m_resizeConstants || s.desc.ArraySize != 1 || part.Size.w <= 0 || part.Size.h <= 0) return false;
            if (!same(fov.LeftTan, target.LeftTan) || !same(fov.RightTan, target.RightTan) || !same(fov.UpTan, target.UpTan) ||
                !same(fov.DownTan, target.DownTan)) {
                return false;
            }
            const float w = (float)part.Size.w, h = (float)part.Size.h;
            if (rcvr::SameSize(w, viewport.Width) && rcvr::SameSize(h, viewport.Height)) return false;

            if (!m_between || m_betweenWidth != (UINT)viewport.Width || m_betweenHeight != (UINT)part.Size.h) {
                m_between.Reset();
                m_betweenWidth = (UINT)viewport.Width;
                m_betweenHeight = (UINT)part.Size.h;
                D3D11_TEXTURE2D_DESC desc{};
                desc.Width = m_betweenWidth;
                desc.Height = m_betweenHeight;
                desc.MipLevels = desc.ArraySize = 1;
                // Float: what the filter overshoots by isn't cut off between the steps.
                desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
                desc.SampleDesc.Count = 1;
                desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(m_submissionDevice->CreateTexture2D(&desc, nullptr, m_between.ReleaseAndGetAddressOf())) ||
                    FAILED(m_submissionDevice->CreateRenderTargetView(m_between.Get(), nullptr,
                                                                      m_betweenRTV.ReleaseAndGetAddressOf())) ||
                    FAILED(m_submissionDevice->CreateShaderResourceView(m_between.Get(), nullptr,
                                                                        m_betweenSRV.ReleaseAndGetAddressOf()))) {
                    m_between.Reset();
                    return false;
                }
            }

            const float texW = (float)s.desc.Width, texH = (float)s.desc.Height;
            const float u0 = part.Pos.x / texW, u1 = (part.Pos.x + w) / texW;
            float v0 = part.Pos.y / texH, v1 = (part.Pos.y + h) / texH;
            if (flipY) {  // as ApplyImageRect
                v0 = 1 - v0;
                v1 = 1 - v1;
            }
            const float linear = s.srgb ? 1.f : 0.f;
            const auto pass = [&](ID3D11PixelShader* ps, ID3D11ShaderResourceView* from, ID3D11RenderTargetView* to,
                                  const D3D11_VIEWPORT& vp, const ResizeConstants& constants, ID3D11BlendState* blend) {
                m_submissionContext->UpdateSubresource(m_resizeConstants.Get(), 0, nullptr, &constants, 0, 0);
                m_submissionContext->VSSetShader(m_resizeVS.Get(), nullptr, 0);
                m_submissionContext->PSSetShader(ps, nullptr, 0);
                m_submissionContext->VSSetConstantBuffers(0, 1, m_resizeConstants.GetAddressOf());
                m_submissionContext->PSSetConstantBuffers(0, 1, m_resizeConstants.GetAddressOf());
                m_submissionContext->OMSetRenderTargets(1, &to, nullptr);
                m_submissionContext->OMSetBlendState(blend, nullptr, 0xffffffff);
                m_submissionContext->RSSetViewports(1, &vp);
                m_submissionContext->PSSetShaderResources(0, 1, &from);
                m_submissionContext->Draw(3, 0);
                ID3D11ShaderResourceView* none = nullptr;
                m_submissionContext->PSSetShaderResources(0, 1, &none);
            };
            pass(m_acrossPS.Get(), s.SRVs[s.lastCommittedIndex].Get(), m_betweenRTV.Get(),
                 {0, 0, (float)m_betweenWidth, (float)m_betweenHeight, 0, 1},
                 {{u0, v0, u1, v1},
                  {1, 0, rcvr::ResizeKernel(w / viewport.Width), 0},
                  {u0 + 0.5f / texW, u1 - 0.5f / texW, linear, 0}},
                 nullptr);
            pass(m_downPS.Get(), m_betweenSRV.Get(), rtv, viewport,
                 {{0, 0, 1, 1},
                  {0, 1, rcvr::ResizeKernel(h / viewport.Height), 0},
                  {0.5f / m_betweenHeight, 1 - 0.5f / m_betweenHeight, linear, 0}},
                 m_blendState.Get());
            return true;
        }

        void DrawQuad(const ovrLayerQuad& quad, const ovrPosef* eyePoses, float eyeWidth, float eyeHeight) {
            if (!m_swapchains.count(quad.ColorTexture)) return;
            Swapchain* s = (Swapchain*)quad.ColorTexture;
            if (!s->SRVs[s->lastCommittedIndex]) return;

            OVR::Posef head;
            {
                std::shared_lock lock(m_hmdPoseMutex);
                head = m_hmdPose.ThePose;
            }
            OVR::Posef quadPose(quad.QuadPoseCenter);
            if (quad.Header.Flags & ovrLayerFlag_HeadLocked) {
                quadPose = head * quadPose;
            }
            const float hw = quad.QuadSize.x / 2, hh = quad.QuadSize.y / 2;
            const OVR::Vector3f local[4] = {{-hw, hh, 0}, {hw, hh, 0}, {-hw, -hh, 0}, {hw, -hh, 0}};

            m_submissionContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
            m_submissionContext->VSSetShader(m_quadVS.Get(), nullptr, 0);
            m_submissionContext->PSSetShader(m_quadPS.Get(), nullptr, 0);
            m_submissionContext->VSSetConstantBuffers(0, 1, m_quadConstants.GetAddressOf());
            m_submissionContext->PSSetShaderResources(0, 1, s->SRVs[s->lastCommittedIndex].GetAddressOf());
            for (int eye = 0; eye < 2; eye++) {
                OVR::Posef eyePose;
                if (eyePoses) {
                    eyePose = eyePoses[eye];
                } else {
                    eyePose = head * OVR::Posef(m_eyePose[eye]);
                }
                const OVR::Matrix4f proj = ovrMatrix4f_Projection(m_eyeFov[eye], 0.01f, 1000.f, ovrProjection_None);
                const OVR::Matrix4f view = OVR::Matrix4f(eyePose.Inverted());
                QuadConstants c{};
                for (int i = 0; i < 4; i++) {
                    const OVR::Vector3f world = quadPose.Transform(local[i]);
                    const OVR::Vector4f clip = proj.Transform(view.Transform(OVR::Vector4f(world.x, world.y, world.z, 1.f)));
                    c.corners[i][0] = clip.x;
                    c.corners[i][1] = clip.y;
                    c.corners[i][2] = std::clamp(clip.z, -clip.w, clip.w);
                    c.corners[i][3] = clip.w;
                }
                c.uvRect[0] = (float)quad.Viewport.Pos.x / s->desc.Width;
                c.uvRect[1] = (float)quad.Viewport.Pos.y / s->desc.Height;
                c.uvRect[2] = (float)quad.Viewport.Size.w / s->desc.Width;
                c.uvRect[3] = (float)quad.Viewport.Size.h / s->desc.Height;
                if (quad.Header.Flags & ovrLayerFlag_TextureOriginAtBottomLeft) {
                    c.uvRect[1] += c.uvRect[3];
                    c.uvRect[3] = -c.uvRect[3];
                }
                D3D11_MAPPED_SUBRESOURCE mapped;
                if (FAILED(m_submissionContext->Map(m_quadConstants.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) continue;
                memcpy(mapped.pData, &c, sizeof(c));
                m_submissionContext->Unmap(m_quadConstants.Get(), 0);
                D3D11_VIEWPORT viewport{eye * eyeWidth, 0, eyeWidth, eyeHeight, 0, 1};
                m_submissionContext->RSSetViewports(1, &viewport);
                m_submissionContext->Draw(4, 0);
            }
        }

        static ovrPosef ToOvrPose(const rcvr::BridgePose& p) {
            ovrPosef pose;
            pose.Orientation = {p.orientation[0], p.orientation[1], p.orientation[2], p.orientation[3]};
            pose.Position = {p.position[0], p.position[1], p.position[2]};
            return pose;
        }

        // Pulls the latest headset sample from the bridge (cheap; seqlock read).
        void RefreshTracking() {
            if (!m_bridge.shared() && !m_bridge.Open()) return;
            rcvr::TrackingSnapshot t;
            if (!rcvr::ReadTracking(m_bridge.shared(), t) || t.sequence == m_lastTracking.sequence) return;
            const bool connected = m_bridge.shared()->headsetConnected != 0;
            // Poses are predicted for the headset's target display time.
            const double poseTime = double(t.targetDisplayPcNs) / 1e9;
            {
                std::unique_lock lock(m_hmdPoseMutex);
                m_lastTracking = t;
                m_hmdPose.ThePose = ToOvrPose(t.hmd);
                m_hmdPose.LinearVelocity = {t.hmd.linearVelocity[0], t.hmd.linearVelocity[1], t.hmd.linearVelocity[2]};
                m_hmdPose.AngularVelocity = {t.hmd.angularVelocity[0], t.hmd.angularVelocity[1], t.hmd.angularVelocity[2]};
                m_hmdPose.LinearAcceleration = {};
                m_hmdPose.AngularAcceleration = {};
                m_hmdPose.TimeInSeconds = poseTime;
            }
            std::unique_lock lock(m_controllerMutex);
            m_controllerSides = 0;
            ovrInputState& in = m_controllerButtons;
            in = {};
            in.ControllerType = ovrControllerType_Touch;
            in.TimeInSeconds = poseTime;
            for (int side = 0; side < 2; side++) {
                const auto& c = t.controllers[side];
                if (!connected || !(c.flags & 1)) continue;
                m_controllerSides |= 1u << side;
                ovrPoseStatef& ps = m_controllerPose[side];
                const OVR::Posef grip(ToOvrPose(c.pose));
                ps.ThePose = grip * m_gripToOvr[side];
                ps.LinearVelocity = {c.pose.linearVelocity[0], c.pose.linearVelocity[1], c.pose.linearVelocity[2]};
                ps.AngularVelocity = {c.pose.angularVelocity[0], c.pose.angularVelocity[1], c.pose.angularVelocity[2]};
                ps.LinearAcceleration = {};
                ps.AngularAcceleration = {};
                ps.TimeInSeconds = poseTime;

                const uint32_t b = c.buttons;
                auto set = [&](bool cond, unsigned mask, unsigned& field) {
                    if (cond) field |= mask;
                };
                if (side == 0) {
                    set(b & (1u << 2), ovrButton_X, in.Buttons);
                    set(b & (1u << 3), ovrButton_Y, in.Buttons);
                    set(b & (1u << 4), ovrButton_Enter, in.Buttons);
                    set(b & (1u << 6), ovrButton_LThumb, in.Buttons);
                    set(b & (1u << 18), ovrTouch_X, in.Touches);
                    set(b & (1u << 19), ovrTouch_Y, in.Touches);
                    set(b & (1u << 20), ovrTouch_LThumb, in.Touches);
                    set(b & (1u << 21), ovrTouch_LIndexTrigger, in.Touches);
                    set(b & (1u << 22), ovrTouch_LThumbRest, in.Touches);
                } else {
                    set(b & (1u << 0), ovrButton_A, in.Buttons);
                    set(b & (1u << 1), ovrButton_B, in.Buttons);
                    set(b & (1u << 6), ovrButton_RThumb, in.Buttons);
                    set(b & (1u << 16), ovrTouch_A, in.Touches);
                    set(b & (1u << 17), ovrTouch_B, in.Touches);
                    set(b & (1u << 20), ovrTouch_RThumb, in.Touches);
                    set(b & (1u << 21), ovrTouch_RIndexTrigger, in.Touches);
                    set(b & (1u << 22), ovrTouch_RThumbRest, in.Touches);
                }
                in.IndexTriggerRaw[side] = c.trigger;
                in.HandTriggerRaw[side] = c.grip;
                in.ThumbstickRaw[side] = {c.thumbstick[0], c.thumbstick[1]};
            }
        }

        ovrPoseStatef PropagatePose(const ovrPoseStatef& pose, double time) const {
            const float deltaTime = (float)(time - pose.TimeInSeconds);
            if (std::abs(deltaTime) < FLT_EPSILON || std::abs(deltaTime) > 0.1f) {
                return pose;
            }
            ovrPoseStatef predicted = pose;
            OVR::Vector3f position = pose.ThePose.Position;
            position += OVR::Vector3f(pose.LinearVelocity) * deltaTime;
            predicted.ThePose.Position = position;
            OVR::Quatf orientation = pose.ThePose.Orientation;
            predicted.ThePose.Orientation = orientation.TimeIntegrate(pose.AngularVelocity, pose.AngularAcceleration, deltaTime);
            predicted.TimeInSeconds = time;
            return predicted;
        }

        mutable rcvr::BridgeClient m_bridge;
        rcvr::DisplayConfig m_config{};
        rcvr::TrackingSnapshot m_lastTracking{};
        OVR::Posef m_gripToOvr[2];
        float m_lastVibration[2]{};
        ComPtr<ID3D11Texture2D> m_slots[rcvr::kFrameSlots];
        LONG m_slotGeneration{-1};
        uint64_t m_frameIndex{0};

        std::thread m_serverThread;
        std::atomic<bool> m_terminateServerThread = false;

        LUID m_adapterLuid{};
        ComPtr<ID3D11Device> m_submissionDevice;
        ComPtr<ID3D11DeviceContext> m_submissionContext;
        ComPtr<ID3D11VertexShader> m_reprojectVS;
        ComPtr<ID3D11PixelShader> m_reprojectPS;
        ComPtr<ID3D11VertexShader> m_resizeVS;
        ComPtr<ID3D11PixelShader> m_acrossPS, m_downPS;
        ComPtr<ID3D11Buffer> m_resizeConstants;
        // Between the two steps of resizing: as wide as the picture becomes, as tall as it was.
        ComPtr<ID3D11Texture2D> m_between;
        ComPtr<ID3D11RenderTargetView> m_betweenRTV;
        ComPtr<ID3D11ShaderResourceView> m_betweenSRV;
        UINT m_betweenWidth{0}, m_betweenHeight{0};
        ComPtr<ID3D11VertexShader> m_quadVS;
        ComPtr<ID3D11PixelShader> m_quadPS;
        ComPtr<ID3D11Buffer> m_constantsBuffer;
        ComPtr<ID3D11Buffer> m_quadConstants;
        ComPtr<ID3D11DepthStencilState> m_noDepthTestState;
        ComPtr<ID3D11BlendState> m_blendState;
        ComPtr<ID3D11SamplerState> m_linearSampler;
        ComPtr<ID3D11RasterizerState> m_rasterizer;

        float m_displayRate{};
        float m_photonsTime{0};
        ovrSizei m_recommendedResolution{};
        ovrFovPort m_eyeFov[ovrEye_Count]{};
        bool m_useStageTracking{false};

        mutable std::shared_mutex m_swapchainMutex;
        std::unordered_set<void*> m_swapchains;

        mutable std::shared_mutex m_controllerMutex;
        uint32_t m_controllerSides{0};
        ovrPoseStatef m_controllerPose[ovrHand_Count]{{OVR::Posef::Identity()}, {OVR::Posef::Identity()}};
        ovrInputState m_controllerButtons{};

        mutable std::shared_mutex m_hmdPoseMutex;
        ovrPoseStatef m_hmdPose{OVR::Posef::Identity()};
        ovrPosef m_eyePose[ovrEye_Count]{OVR::Posef::Identity(), OVR::Posef::Identity()};

        mutable std::mutex m_frameMutex;
        long long m_lastSignaledVsync{};
        long long m_lastWaitedFrame{};
        double m_nextFramePredictedDisplayTime{0.0};
        std::condition_variable m_frameVsync;
        // The frame SubmitFrame handed over last, for WaitForVsync to wait on (see WaitForStreamer).
        std::atomic<int> m_heldSlot{-1};
        std::atomic<uint64_t> m_heldFrame{0};
        int64_t m_holdOffUntilNs = 0;
    };

} // namespace

namespace ovrnull::driver {

    IDriver* CreateDriver() {
        return new RinCastDriver();
    }

} // namespace ovrnull::driver
