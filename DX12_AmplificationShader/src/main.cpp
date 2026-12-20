// DirectX 12 増幅シェーダー (Amplification Shader) + メッシュシェーダー (Mesh Shader) サンプル
//
//  CPU : メッシュをメッシュレット (最大 64 頂点 / 126 三角形) に分割し GPU バッファへ転送
//  AS  : 1 スレッド = 1 メッシュレット。視錐台 / 法線コーンカリングで描画するメッシュレットを選択
//  MS  : 1 グループ = 1 メッシュレット。頂点と三角形を出力
//  PS  : ライティング
//
//  [A] キーで増幅シェーダーを使わない (MS のみの) パイプラインに切り替えられる。

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>

#include <d3d12.h>
#include <dxgi1_6.h>
#include <DirectXMath.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <vector>

#include "Meshlet.h"
#include "VideoRecorder.h"

// FxCompile (dxc) がビルド時に生成するシェーダーバイトコード (g_<ファイル名>)
#include "CompiledShaders/AmplificationShader.h"
#include "CompiledShaders/MeshShader.h"
#include "CompiledShaders/MeshShaderNoAS.h"
#include "CompiledShaders/PixelShader.h"

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace
{
    constexpr UINT        kFrameCount   = 2;
    constexpr DXGI_FORMAT kBackFormat   = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr DXGI_FORMAT kDepthFormat  = DXGI_FORMAT_D32_FLOAT;
    constexpr UINT        kASGroupSize  = 32;  // Common.hlsli の AS_GROUP_SIZE と一致
    constexpr UINT        kMaxGridSize  = 16;

    constexpr UINT kFlagFrustumCull  = 0x1;
    constexpr UINT kFlagConeCull     = 0x2;
    constexpr UINT kFlagMeshletColor = 0x4;

    void ThrowIfFailed(HRESULT hr, const char* what)
    {
        if (FAILED(hr))
        {
            char buf[256];
            sprintf_s(buf, "%s failed (HRESULT = 0x%08X)", what, static_cast<unsigned>(hr));
            throw std::runtime_error(buf);
        }
    }

    // Common.hlsli の cbuffer SceneConstants と同じレイアウト
    struct SceneConstants
    {
        XMFLOAT4X4 viewProj;
        XMFLOAT4   planes[6];
        XMFLOAT3   cullCameraPos;
        float      time;
        XMFLOAT3   cameraPos;
        uint32_t   meshletCount;
        uint32_t   gridSize;
        uint32_t   instanceCount;
        uint32_t   flags;
        uint32_t   pad;
    };
    static_assert(sizeof(SceneConstants) % 16 == 0, "cbuffer size must be a multiple of 16");
    constexpr UINT kConstantBufferSize = (sizeof(SceneConstants) + 255) & ~255u;

    // ------------------------------------------------------------------
    // メッシュシェーダー用 PSO はパイプラインステートストリームで作成する。
    // (d3dx12.h の CD3DX12_PIPELINE_STATE_STREAM_SUBOBJECT と同等の最小実装)
    // ------------------------------------------------------------------
#pragma warning(push)
#pragma warning(disable : 4324) // alignas によるパディングは意図通り
    template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, typename T>
    struct alignas(void*) StreamSubobject
    {
        D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
        T                                   value{};
    };
#pragma warning(pop)

    using SubRootSignature = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*>;
    using SubAS            = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS, D3D12_SHADER_BYTECODE>;
    using SubMS            = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS, D3D12_SHADER_BYTECODE>;
    using SubPS            = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE>;
    using SubRasterizer    = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC>;
    using SubBlend         = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC>;
    using SubDepthStencil  = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC>;
    using SubDSVFormat     = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT>;
    using SubRTVFormats    = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY>;
    using SubSampleDesc    = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC>;
    using SubSampleMask    = StreamSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT>;

    // AS あり / なしで共通の固定機能ステート
    struct CommonStateStream
    {
        SubPS           ps;
        SubRasterizer   rasterizer;
        SubBlend        blend;
        SubDepthStencil depthStencil;
        SubDSVFormat    dsvFormat;
        SubRTVFormats   rtvFormats;
        SubSampleDesc   sampleDesc;
        SubSampleMask   sampleMask;
    };

    struct PipelineStreamWithAS
    {
        SubRootSignature  rootSignature;
        SubAS             as;
        SubMS             ms;
        CommonStateStream common;
    };

    struct PipelineStreamNoAS
    {
        SubRootSignature  rootSignature;
        SubMS             ms;
        CommonStateStream common;
    };

    void InitCommonState(CommonStateStream& s)
    {
        s.ps.value = { g_PixelShader, sizeof(g_PixelShader) };

        D3D12_RASTERIZER_DESC& rs = s.rasterizer.value;
        rs.FillMode              = D3D12_FILL_MODE_SOLID;
        rs.CullMode              = D3D12_CULL_MODE_BACK;
        rs.FrontCounterClockwise = FALSE;
        rs.DepthClipEnable       = TRUE;

        D3D12_BLEND_DESC& bs = s.blend.value;
        for (auto& rt : bs.RenderTarget)
        {
            rt.SrcBlend              = D3D12_BLEND_ONE;
            rt.DestBlend             = D3D12_BLEND_ZERO;
            rt.BlendOp               = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha         = D3D12_BLEND_ONE;
            rt.DestBlendAlpha        = D3D12_BLEND_ZERO;
            rt.BlendOpAlpha          = D3D12_BLEND_OP_ADD;
            rt.LogicOp               = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }

        D3D12_DEPTH_STENCIL_DESC& ds = s.depthStencil.value;
        ds.DepthEnable    = TRUE;
        ds.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
        ds.DepthFunc      = D3D12_COMPARISON_FUNC_LESS;

        s.dsvFormat.value                     = kDepthFormat;
        s.rtvFormats.value.NumRenderTargets   = 1;
        s.rtvFormats.value.RTFormats[0]       = kBackFormat;
        s.sampleDesc.value                    = { 1, 0 };
        s.sampleMask.value                    = UINT_MAX;
    }

    D3D12_RESOURCE_BARRIER TransitionBarrier(ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource   = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter  = after;
        return b;
    }

    D3D12_RESOURCE_DESC BufferDesc(UINT64 size)
    {
        D3D12_RESOURCE_DESC d{};
        d.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width            = size;
        d.Height           = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels        = 1;
        d.SampleDesc       = { 1, 0 };
        d.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return d;
    }

    D3D12_HEAP_PROPERTIES HeapProps(D3D12_HEAP_TYPE type)
    {
        D3D12_HEAP_PROPERTIES p{};
        p.Type = type;
        return p;
    }
}


class App
{
public:
    bool Initialize(HWND hwnd);
    // --record <out.mp4> [--stills <dir>]: 台本どおりに操作しながら固定 30fps で録画して終了する
    bool StartRecording(const std::wstring& videoPath, const std::wstring& stillsDir);
    void Shutdown();
    void Tick();
    void OnResize(UINT width, UINT height);
    void OnKeyDown(WPARAM key);
    void OnMouseMove(int x, int y, bool leftDown);
    void OnMouseWheel(int delta);

private:
    bool CreateDevice();
    void CreateCommandObjects();
    void CreateSwapChain();
    void CreateSizeDependentResources();
    void ReleaseSizeDependentResources();
    void CreateRootSignatureAndPipelines();
    void UploadMeshletData();
    void CreateConstantBuffersAndQueries();
    void Update(float dt);
    void Render();
    void MoveToNextFrame();
    void WaitForGpu();
    void ReadPipelineStatistics();
    void UpdateTitle(float dt);
    void ApplyRecordingScript(float t);
    void CaptureRecordedFrame();

    HWND m_hwnd   = nullptr;
    UINT m_width  = 1280;
    UINT m_height = 720;

    ComPtr<IDXGIFactory6>              m_factory;
    ComPtr<ID3D12Device2>              m_device;
    ComPtr<ID3D12CommandQueue>         m_queue;
    ComPtr<IDXGISwapChain3>            m_swapChain;
    ComPtr<ID3D12CommandAllocator>     m_allocators[kFrameCount];
    ComPtr<ID3D12GraphicsCommandList6> m_cmdList;
    ComPtr<ID3D12Resource>             m_backBuffers[kFrameCount];
    ComPtr<ID3D12Resource>             m_depthBuffer;
    ComPtr<ID3D12DescriptorHeap>       m_rtvHeap;
    ComPtr<ID3D12DescriptorHeap>       m_dsvHeap;
    UINT                               m_rtvStride = 0;

    ComPtr<ID3D12Fence> m_fence;
    HANDLE              m_fenceEvent = nullptr;
    UINT64              m_fenceValues[kFrameCount] = {};
    UINT64              m_nextFenceValue = 1;
    UINT                m_frameIndex = 0;

    ComPtr<ID3D12RootSignature> m_rootSignature;
    ComPtr<ID3D12PipelineState> m_psoWithAS;
    ComPtr<ID3D12PipelineState> m_psoNoAS;

    // メッシュレットデータ (DEFAULT ヒープ, ルート SRV で参照)
    ComPtr<ID3D12Resource> m_vertexBuffer;
    ComPtr<ID3D12Resource> m_meshletBuffer;
    ComPtr<ID3D12Resource> m_uniqueVertexIndexBuffer;
    ComPtr<ID3D12Resource> m_primitiveIndexBuffer;
    ComPtr<ID3D12Resource> m_cullDataBuffer;
    UINT                   m_meshletCount  = 0;
    UINT                   m_triangleCount = 0;

    // フレームごとの定数バッファ (UPLOAD ヒープ, 永続マップ)
    ComPtr<ID3D12Resource> m_constantBuffer;
    uint8_t*               m_cbMapped = nullptr;

    // パイプライン統計 (MS が出力したプリミティブ数など)
    bool                                  m_statsSupported = false;
    ComPtr<ID3D12QueryHeap>               m_queryHeap;
    ComPtr<ID3D12Resource>                m_queryReadback;
    bool                                  m_queryValid[kFrameCount] = {};
    D3D12_QUERY_DATA_PIPELINE_STATISTICS1 m_lastStats{};

    // シーン状態
    bool     m_useAS         = true;
    bool     m_frustumCull   = true;
    bool     m_coneCull      = true;
    bool     m_meshletColor  = true;
    bool     m_paused        = false;
    bool     m_lockCulling   = false;
    UINT     m_gridSize      = 10;
    float    m_time          = 0.0f;
    float    m_yaw           = 0.6f;
    float    m_pitch         = 0.35f;
    float    m_distance      = 24.0f;
    int      m_lastMouseX    = 0;
    int      m_lastMouseY    = 0;
    bool     m_dragging      = false;
    XMFLOAT3 m_lockedCameraPos{};
    XMFLOAT4 m_lockedPlanes[6]{};
    bool     m_resizePending = false;

    std::chrono::steady_clock::time_point m_lastTime;
    float m_titleTimer  = 0.0f;
    int   m_titleFrames = 0;

    // 録画モード
    bool                   m_recording      = false;
    VideoRecorder          m_recorder;
    std::wstring           m_stillsDir;
    UINT                   m_recordFrame    = 0;
    std::wstring           m_caption;
    ComPtr<ID3D12Resource> m_captureReadback;
    UINT                   m_capturePitch   = 0;
    std::vector<uint8_t>   m_captureBgra;
};

// ----------------------------------------------------------------------
// 初期化
// ----------------------------------------------------------------------
bool App::Initialize(HWND hwnd)
{
    m_hwnd = hwnd;
    RECT rc;
    GetClientRect(hwnd, &rc);
    m_width  = std::max<UINT>(1, rc.right - rc.left);
    m_height = std::max<UINT>(1, rc.bottom - rc.top);

    if (!CreateDevice())
    {
        return false;
    }
    CreateCommandObjects();
    CreateSwapChain();
    CreateSizeDependentResources();
    CreateRootSignatureAndPipelines();
    CreateConstantBuffersAndQueries();
    UploadMeshletData();

    m_lastTime = std::chrono::steady_clock::now();
    return true;
}

bool App::CreateDevice()
{
    UINT factoryFlags = 0;
#if defined(_DEBUG)
    {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
        {
            debug->EnableDebugLayer();
            factoryFlags |= DXGI_CREATE_FACTORY_DEBUG;
        }
    }
#endif
    ThrowIfFailed(CreateDXGIFactory2(factoryFlags, IID_PPV_ARGS(&m_factory)), "CreateDXGIFactory2");

    // メッシュシェーダーに対応したハードウェアアダプターを探す
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT i = 0;
         m_factory->EnumAdapterByGpuPreference(i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) != DXGI_ERROR_NOT_FOUND;
         ++i)
    {
        DXGI_ADAPTER_DESC1 desc;
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
        {
            continue;
        }

        ComPtr<ID3D12Device2> device;
        if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device))))
        {
            continue;
        }

        D3D12_FEATURE_DATA_SHADER_MODEL   sm = { D3D_SHADER_MODEL_6_5 };
        D3D12_FEATURE_DATA_D3D12_OPTIONS7 opt7{};
        if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) ||
            sm.HighestShaderModel < D3D_SHADER_MODEL_6_5 ||
            FAILED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opt7, sizeof(opt7))) ||
            opt7.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED)
        {
            continue;
        }

        D3D12_FEATURE_DATA_D3D12_OPTIONS9 opt9{};
        if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &opt9, sizeof(opt9))))
        {
            m_statsSupported = opt9.MeshShaderPipelineStatsSupported != FALSE;
        }

        m_device = device;
#if defined(_DEBUG)
        // デバッグレイヤーがエラーを報告したら即座にブレークする
        ComPtr<ID3D12InfoQueue> infoQueue;
        if (SUCCEEDED(m_device.As(&infoQueue)))
        {
            infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, TRUE);
            infoQueue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, TRUE);
        }
#endif
        OutputDebugStringW((L"Using adapter: " + std::wstring(desc.Description) + L"\n").c_str());
        break;
    }

    if (!m_device)
    {
        MessageBoxW(m_hwnd,
                    L"メッシュシェーダー (Shader Model 6.5 / Mesh Shader Tier 1) に対応した GPU が見つかりませんでした。\n"
                    L"NVIDIA Turing (RTX 20) 以降、AMD RDNA2 (RX 6000) 以降、Intel Arc などが必要です。\n"
                    L"GPU ドライバーも最新に更新してください。",
                    L"DX12 Amplification Shader", MB_ICONERROR | MB_OK);
        return false;
    }
    return true;
}

void App::CreateCommandObjects()
{
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ThrowIfFailed(m_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&m_queue)), "CreateCommandQueue");

    for (UINT i = 0; i < kFrameCount; ++i)
    {
        ThrowIfFailed(m_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocators[i])),
                      "CreateCommandAllocator");
    }
    ThrowIfFailed(m_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocators[0].Get(), nullptr,
                                              IID_PPV_ARGS(&m_cmdList)),
                  "CreateCommandList");
    ThrowIfFailed(m_cmdList->Close(), "Close");

    ThrowIfFailed(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)), "CreateFence");
    m_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    D3D12_DESCRIPTOR_HEAP_DESC rtvDesc{};
    rtvDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rtvDesc.NumDescriptors = kFrameCount;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&rtvDesc, IID_PPV_ARGS(&m_rtvHeap)), "CreateDescriptorHeap(RTV)");
    m_rtvStride = m_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    D3D12_DESCRIPTOR_HEAP_DESC dsvDesc{};
    dsvDesc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    dsvDesc.NumDescriptors = 1;
    ThrowIfFailed(m_device->CreateDescriptorHeap(&dsvDesc, IID_PPV_ARGS(&m_dsvHeap)), "CreateDescriptorHeap(DSV)");
}

void App::CreateSwapChain()
{
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width       = m_width;
    sd.Height      = m_height;
    sd.Format      = kBackFormat;
    sd.SampleDesc  = { 1, 0 };
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFrameCount;
    sd.SwapEffect  = DXGI_SWAP_EFFECT_FLIP_DISCARD;

    ComPtr<IDXGISwapChain1> sc;
    ThrowIfFailed(m_factory->CreateSwapChainForHwnd(m_queue.Get(), m_hwnd, &sd, nullptr, nullptr, &sc),
                  "CreateSwapChainForHwnd");
    ThrowIfFailed(m_factory->MakeWindowAssociation(m_hwnd, DXGI_MWA_NO_ALT_ENTER), "MakeWindowAssociation");
    ThrowIfFailed(sc.As(&m_swapChain), "IDXGISwapChain3");
    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
}

void App::CreateSizeDependentResources()
{
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < kFrameCount; ++i)
    {
        ThrowIfFailed(m_swapChain->GetBuffer(i, IID_PPV_ARGS(&m_backBuffers[i])), "GetBuffer");
        m_device->CreateRenderTargetView(m_backBuffers[i].Get(), nullptr, rtv);
        rtv.ptr += m_rtvStride;
    }

    D3D12_RESOURCE_DESC dd{};
    dd.Dimension        = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    dd.Width            = m_width;
    dd.Height           = m_height;
    dd.DepthOrArraySize = 1;
    dd.MipLevels        = 1;
    dd.Format           = kDepthFormat;
    dd.SampleDesc       = { 1, 0 };
    dd.Flags            = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;

    D3D12_CLEAR_VALUE clear{};
    clear.Format             = kDepthFormat;
    clear.DepthStencil.Depth = 1.0f;

    D3D12_HEAP_PROPERTIES heap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    ThrowIfFailed(m_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                    &clear, IID_PPV_ARGS(&m_depthBuffer)),
                  "CreateCommittedResource(Depth)");
    m_device->CreateDepthStencilView(m_depthBuffer.Get(), nullptr, m_dsvHeap->GetCPUDescriptorHandleForHeapStart());
}

void App::ReleaseSizeDependentResources()
{
    for (auto& bb : m_backBuffers)
    {
        bb.Reset();
    }
    m_depthBuffer.Reset();
}

void App::CreateRootSignatureAndPipelines()
{
    // ルートシグネチャ: b0 = 定数バッファ, t0..t4 = メッシュレット関連の StructuredBuffer (ルート SRV)
    D3D12_ROOT_PARAMETER params[6]{};
    params[0].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[0].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;
    for (UINT i = 0; i < 5; ++i)
    {
        params[1 + i].ParameterType             = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1 + i].Descriptor.ShaderRegister = i;
        params[1 + i].ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;
    }

    D3D12_ROOT_SIGNATURE_DESC rsDesc{};
    rsDesc.NumParameters = _countof(params);
    rsDesc.pParameters   = params;
    rsDesc.Flags         = D3D12_ROOT_SIGNATURE_FLAG_NONE; // 入力アセンブラは使わない

    ComPtr<ID3DBlob> blob, error;
    HRESULT hr = D3D12SerializeRootSignature(&rsDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
    if (FAILED(hr) && error)
    {
        OutputDebugStringA(static_cast<const char*>(error->GetBufferPointer()));
    }
    ThrowIfFailed(hr, "D3D12SerializeRootSignature");
    ThrowIfFailed(m_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                IID_PPV_ARGS(&m_rootSignature)),
                  "CreateRootSignature");

    // --- 増幅シェーダー + メッシュシェーダー + ピクセルシェーダー ---
    {
        PipelineStreamWithAS stream{};
        stream.rootSignature.value = m_rootSignature.Get();
        stream.as.value            = { g_AmplificationShader, sizeof(g_AmplificationShader) };
        stream.ms.value            = { g_MeshShader, sizeof(g_MeshShader) };
        InitCommonState(stream.common);

        D3D12_PIPELINE_STATE_STREAM_DESC desc{ sizeof(stream), &stream };
        ThrowIfFailed(m_device->CreatePipelineState(&desc, IID_PPV_ARGS(&m_psoWithAS)), "CreatePipelineState(AS+MS)");
    }

    // --- 増幅シェーダーを省略: メッシュシェーダー + ピクセルシェーダー ---
    {
        PipelineStreamNoAS stream{};
        stream.rootSignature.value = m_rootSignature.Get();
        stream.ms.value            = { g_MeshShaderNoAS, sizeof(g_MeshShaderNoAS) };
        InitCommonState(stream.common);

        D3D12_PIPELINE_STATE_STREAM_DESC desc{ sizeof(stream), &stream };
        ThrowIfFailed(m_device->CreatePipelineState(&desc, IID_PPV_ARGS(&m_psoNoAS)), "CreatePipelineState(MS)");
    }
}

void App::CreateConstantBuffersAndQueries()
{
    D3D12_HEAP_PROPERTIES upload = HeapProps(D3D12_HEAP_TYPE_UPLOAD);
    D3D12_RESOURCE_DESC   cbDesc = BufferDesc(static_cast<UINT64>(kConstantBufferSize) * kFrameCount);
    ThrowIfFailed(m_device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &cbDesc,
                                                    D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                    IID_PPV_ARGS(&m_constantBuffer)),
                  "CreateCommittedResource(CB)");
    D3D12_RANGE noRead{ 0, 0 };
    ThrowIfFailed(m_constantBuffer->Map(0, &noRead, reinterpret_cast<void**>(&m_cbMapped)), "Map(CB)");

    if (m_statsSupported)
    {
        D3D12_QUERY_HEAP_DESC qh{};
        qh.Type  = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1;
        qh.Count = kFrameCount;
        if (FAILED(m_device->CreateQueryHeap(&qh, IID_PPV_ARGS(&m_queryHeap))))
        {
            m_statsSupported = false;
            return;
        }

        D3D12_HEAP_PROPERTIES readback = HeapProps(D3D12_HEAP_TYPE_READBACK);
        D3D12_RESOURCE_DESC   rbDesc   = BufferDesc(sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) * kFrameCount);
        ThrowIfFailed(m_device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &rbDesc,
                                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                        IID_PPV_ARGS(&m_queryReadback)),
                      "CreateCommittedResource(Readback)");
    }
}

void App::UploadMeshletData()
{
    // 56 x 28 分割のトーラスを 7x7 の四角形パッチ (64 頂点 / 98 三角形) ごとにメッシュレット化 → 32 メッシュレット
    MeshletMesh mesh = CreateTorusMeshlets(1.0f, 0.38f, 56, 28, 7);
    m_meshletCount  = static_cast<UINT>(mesh.meshlets.size());
    m_triangleCount = mesh.triangleCount;

    char msg[256];
    sprintf_s(msg, "Meshlets: %u, Triangles: %u, Vertices: %zu\n", m_meshletCount, m_triangleCount, mesh.vertices.size());
    OutputDebugStringA(msg);

    struct UploadItem
    {
        const void*             data;
        UINT64                  size;
        ComPtr<ID3D12Resource>* target;
    };
    const UploadItem items[] = {
        { mesh.vertices.data(),            mesh.vertices.size() * sizeof(Vertex),              &m_vertexBuffer },
        { mesh.meshlets.data(),            mesh.meshlets.size() * sizeof(Meshlet),             &m_meshletBuffer },
        { mesh.uniqueVertexIndices.data(), mesh.uniqueVertexIndices.size() * sizeof(uint32_t), &m_uniqueVertexIndexBuffer },
        { mesh.primitiveIndices.data(),    mesh.primitiveIndices.size() * sizeof(uint32_t),    &m_primitiveIndexBuffer },
        { mesh.cullData.data(),            mesh.cullData.size() * sizeof(MeshletCullData),     &m_cullDataBuffer },
    };

    ThrowIfFailed(m_allocators[m_frameIndex]->Reset(), "Reset(Allocator)");
    ThrowIfFailed(m_cmdList->Reset(m_allocators[m_frameIndex].Get(), nullptr), "Reset(CommandList)");

    std::vector<ComPtr<ID3D12Resource>> uploads;
    std::vector<D3D12_RESOURCE_BARRIER> barriers;
    D3D12_HEAP_PROPERTIES defaultHeap = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_HEAP_PROPERTIES uploadHeap  = HeapProps(D3D12_HEAP_TYPE_UPLOAD);

    for (const UploadItem& item : items)
    {
        D3D12_RESOURCE_DESC desc = BufferDesc(item.size);

        // バッファは COMMON で作成し、コピー時に暗黙的に COPY_DEST へ昇格させる
        ThrowIfFailed(m_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                        IID_PPV_ARGS(item.target->ReleaseAndGetAddressOf())),
                      "CreateCommittedResource(Default)");

        ComPtr<ID3D12Resource> upload;
        ThrowIfFailed(m_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &desc,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&upload)),
                      "CreateCommittedResource(Upload)");
        void*       mapped = nullptr;
        D3D12_RANGE noRead{ 0, 0 };
        ThrowIfFailed(upload->Map(0, &noRead, &mapped), "Map(Upload)");
        memcpy(mapped, item.data, static_cast<size_t>(item.size));
        upload->Unmap(0, nullptr);

        m_cmdList->CopyBufferRegion(item.target->Get(), 0, upload.Get(), 0, item.size);
        barriers.push_back(TransitionBarrier(item.target->Get(), D3D12_RESOURCE_STATE_COPY_DEST,
                                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
                                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
        uploads.push_back(upload);
    }
    m_cmdList->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());

    ThrowIfFailed(m_cmdList->Close(), "Close");
    ID3D12CommandList* lists[] = { m_cmdList.Get() };
    m_queue->ExecuteCommandLists(1, lists);
    WaitForGpu(); // アップロードバッファを解放する前に転送完了を待つ
}

void App::Shutdown()
{
    if (m_device && m_fence)
    {
        WaitForGpu();
    }
    if (m_fenceEvent)
    {
        CloseHandle(m_fenceEvent);
        m_fenceEvent = nullptr;
    }
}

// ----------------------------------------------------------------------
// フレーム処理
// ----------------------------------------------------------------------
void App::Tick()
{
    auto  now = std::chrono::steady_clock::now();
    float dt  = std::chrono::duration<float>(now - m_lastTime).count();
    m_lastTime = now;
    if (m_recording)
    {
        dt = 1.0f / 30.0f;
        ApplyRecordingScript(m_recordFrame * dt);
    }

    if (m_resizePending)
    {
        m_resizePending = false;
        WaitForGpu();
        ReleaseSizeDependentResources();
        ThrowIfFailed(m_swapChain->ResizeBuffers(kFrameCount, m_width, m_height, kBackFormat, 0), "ResizeBuffers");
        m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
        CreateSizeDependentResources();
        for (bool& v : m_queryValid)
        {
            v = false;
        }
    }

    Update(dt);
    Render();
    UpdateTitle(dt);
}

void App::Update(float dt)
{
    if (!m_paused)
    {
        m_time += dt;
        if (!m_dragging && !m_recording)
        {
            m_yaw += dt * 0.1f;
        }
    }

    if (m_recording)
    {
        return; // 録画中は台本 (ApplyRecordingScript) がカメラを動かす
    }

    // 矢印キーでカメラを回転, W/S でズーム
    const float rot = 1.2f * dt;
    if (GetAsyncKeyState(VK_LEFT) & 0x8000)  m_yaw   -= rot;
    if (GetAsyncKeyState(VK_RIGHT) & 0x8000) m_yaw   += rot;
    if (GetAsyncKeyState(VK_UP) & 0x8000)    m_pitch += rot;
    if (GetAsyncKeyState(VK_DOWN) & 0x8000)  m_pitch -= rot;
    if (GetAsyncKeyState('W') & 0x8000)      m_distance -= 15.0f * dt;
    if (GetAsyncKeyState('S') & 0x8000)      m_distance += 15.0f * dt;
    m_pitch    = std::clamp(m_pitch, -1.5f, 1.5f);
    m_distance = std::clamp(m_distance, 1.0f, 150.0f);
}

void App::Render()
{
    if (m_width == 0 || m_height == 0)
    {
        return;
    }

    ReadPipelineStatistics();

    // --- カメラと定数バッファ ---
    XMVECTOR eye = XMVectorSet(m_distance * std::cos(m_pitch) * std::sin(m_yaw),
                               m_distance * std::sin(m_pitch),
                               -m_distance * std::cos(m_pitch) * std::cos(m_yaw), 1.0f);
    XMMATRIX view     = XMMatrixLookAtLH(eye, XMVectorZero(), XMVectorSet(0, 1, 0, 0));
    XMMATRIX proj     = XMMatrixPerspectiveFovLH(XMConvertToRadians(60.0f),
                                                 static_cast<float>(m_width) / static_cast<float>(m_height),
                                                 0.1f, 500.0f);
    XMMATRIX viewProj = XMMatrixMultiply(view, proj);

    // ビュー射影行列から視錐台の 6 平面を抽出 (内向き法線, D3D の 0..1 深度)
    XMFLOAT4X4 m;
    XMStoreFloat4x4(&m, viewProj);
    auto col = [&](int j) { return XMVectorSet(m.m[0][j], m.m[1][j], m.m[2][j], m.m[3][j]); };
    const XMVECTOR planes[6] = {
        XMVectorAdd(col(3), col(0)),      // left
        XMVectorSubtract(col(3), col(0)), // right
        XMVectorAdd(col(3), col(1)),      // bottom
        XMVectorSubtract(col(3), col(1)), // top
        col(2),                           // near
        XMVectorSubtract(col(3), col(2)), // far
    };

    // L キーでロック中は、カリング用のカメラ (視錐台と位置) を固定したまま描画カメラだけ動かせる
    if (!m_lockCulling)
    {
        for (int i = 0; i < 6; ++i)
        {
            XMStoreFloat4(&m_lockedPlanes[i], XMPlaneNormalize(planes[i]));
        }
        XMStoreFloat3(&m_lockedCameraPos, eye);
    }

    SceneConstants cb{};
    XMStoreFloat4x4(&cb.viewProj, XMMatrixTranspose(viewProj));
    for (int i = 0; i < 6; ++i)
    {
        cb.planes[i] = m_lockedPlanes[i];
    }
    cb.cullCameraPos = m_lockedCameraPos;
    cb.time          = m_time;
    XMStoreFloat3(&cb.cameraPos, eye);
    cb.meshletCount  = m_meshletCount;
    cb.gridSize      = m_gridSize;
    cb.instanceCount = m_gridSize * m_gridSize * m_gridSize;
    cb.flags         = (m_frustumCull ? kFlagFrustumCull : 0) | (m_coneCull ? kFlagConeCull : 0) |
                       (m_meshletColor ? kFlagMeshletColor : 0);

    const UINT64 cbOffset = static_cast<UINT64>(m_frameIndex) * kConstantBufferSize;
    memcpy(m_cbMapped + cbOffset, &cb, sizeof(cb));

    // --- コマンド記録 ---
    ThrowIfFailed(m_allocators[m_frameIndex]->Reset(), "Reset(Allocator)");
    ThrowIfFailed(m_cmdList->Reset(m_allocators[m_frameIndex].Get(), nullptr), "Reset(CommandList)");

    ID3D12Resource*        backBuffer = m_backBuffers[m_frameIndex].Get();
    D3D12_RESOURCE_BARRIER toRT = TransitionBarrier(backBuffer, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
    m_cmdList->ResourceBarrier(1, &toRT);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv = m_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += static_cast<SIZE_T>(m_frameIndex) * m_rtvStride;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = m_dsvHeap->GetCPUDescriptorHandleForHeapStart();

    const float clearColor[] = { 0.035f, 0.045f, 0.070f, 1.0f }; // PixelShader.hlsl の kBackgroundSrgb と同じ
    m_cmdList->ClearRenderTargetView(rtv, clearColor, 0, nullptr);
    m_cmdList->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr);
    m_cmdList->OMSetRenderTargets(1, &rtv, FALSE, &dsv);

    D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(m_width), static_cast<float>(m_height), 0.0f, 1.0f };
    D3D12_RECT     sc{ 0, 0, static_cast<LONG>(m_width), static_cast<LONG>(m_height) };
    m_cmdList->RSSetViewports(1, &vp);
    m_cmdList->RSSetScissorRects(1, &sc);

    m_cmdList->SetGraphicsRootSignature(m_rootSignature.Get());
    m_cmdList->SetGraphicsRootConstantBufferView(0, m_constantBuffer->GetGPUVirtualAddress() + cbOffset);
    m_cmdList->SetGraphicsRootShaderResourceView(1, m_vertexBuffer->GetGPUVirtualAddress());
    m_cmdList->SetGraphicsRootShaderResourceView(2, m_meshletBuffer->GetGPUVirtualAddress());
    m_cmdList->SetGraphicsRootShaderResourceView(3, m_uniqueVertexIndexBuffer->GetGPUVirtualAddress());
    m_cmdList->SetGraphicsRootShaderResourceView(4, m_primitiveIndexBuffer->GetGPUVirtualAddress());
    m_cmdList->SetGraphicsRootShaderResourceView(5, m_cullDataBuffer->GetGPUVirtualAddress());

    if (m_statsSupported)
    {
        m_cmdList->BeginQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, m_frameIndex);
    }

    const UINT instanceCount = cb.instanceCount;
    if (m_useAS)
    {
        // 増幅シェーダーを起動: 1 グループが 32 メッシュレットをカリング判定する
        m_cmdList->SetPipelineState(m_psoWithAS.Get());
        m_cmdList->DispatchMesh((m_meshletCount + kASGroupSize - 1) / kASGroupSize, instanceCount, 1);
    }
    else
    {
        // 増幅シェーダーなし: 全メッシュレット x 全インスタンスぶんメッシュシェーダーを直接起動
        m_cmdList->SetPipelineState(m_psoNoAS.Get());
        m_cmdList->DispatchMesh(m_meshletCount, instanceCount, 1);
    }

    if (m_statsSupported)
    {
        m_cmdList->EndQuery(m_queryHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, m_frameIndex);
        m_cmdList->ResolveQueryData(m_queryHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, m_frameIndex, 1,
                                    m_queryReadback.Get(),
                                    sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) * m_frameIndex);
        m_queryValid[m_frameIndex] = true;
    }

    D3D12_RESOURCE_STATES backBufferState = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (m_recording)
    {
        // 録画: バックバッファを読み戻し用バッファへコピー
        D3D12_RESOURCE_BARRIER toCopy = TransitionBarrier(backBuffer, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
        m_cmdList->ResourceBarrier(1, &toCopy);
        backBufferState = D3D12_RESOURCE_STATE_COPY_SOURCE;

        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource        = backBuffer;
        src.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource                          = m_captureReadback.Get();
        dst.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint.Format   = kBackFormat;
        dst.PlacedFootprint.Footprint.Width    = m_width;
        dst.PlacedFootprint.Footprint.Height   = m_height;
        dst.PlacedFootprint.Footprint.Depth    = 1;
        dst.PlacedFootprint.Footprint.RowPitch = m_capturePitch;
        m_cmdList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }

    D3D12_RESOURCE_BARRIER toPresent = TransitionBarrier(backBuffer, backBufferState, D3D12_RESOURCE_STATE_PRESENT);
    m_cmdList->ResourceBarrier(1, &toPresent);
    ThrowIfFailed(m_cmdList->Close(), "Close");

    ID3D12CommandList* lists[] = { m_cmdList.Get() };
    m_queue->ExecuteCommandLists(1, lists);

    if (m_recording)
    {
        WaitForGpu();
        CaptureRecordedFrame();
    }

    ThrowIfFailed(m_swapChain->Present(m_recording ? 0 : 1, 0), "Present");

    MoveToNextFrame();
}

// ----------------------------------------------------------------------
// 録画モード (記事用の動画と静止画を作る)
// ----------------------------------------------------------------------
namespace
{
    constexpr float kRecordSeconds = 36.0f;

    float SmoothStep(float edge0, float edge1, float x)
    {
        float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    }

    struct StillShot
    {
        float          time;
        const wchar_t* name;
    };
    const StillShot kStills[] = {
        { 4.0f,  L"as_ms" },
        { 9.0f,  L"cone_off" },
        { 14.0f, L"frustum_off" },
        { 19.0f, L"ms_only" },
        { 28.0f, L"locked" },
        { 34.5f, L"shading_off" },
    };
}

bool App::StartRecording(const std::wstring& videoPath, const std::wstring& stillsDir)
{
    m_stillsDir = stillsDir;

    // 読み戻し用バッファ (行ピッチは 256 バイト境界)
    m_capturePitch = (m_width * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    D3D12_HEAP_PROPERTIES readback = HeapProps(D3D12_HEAP_TYPE_READBACK);
    D3D12_RESOURCE_DESC   desc     = BufferDesc(static_cast<UINT64>(m_capturePitch) * m_height);
    ThrowIfFailed(m_device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                                    nullptr, IID_PPV_ARGS(&m_captureReadback)),
                  "CreateCommittedResource(Capture)");
    m_captureBgra.resize(static_cast<size_t>(m_width) * m_height * 4);

    if (!m_recorder.Open(videoPath, m_width, m_height, 30))
    {
        return false;
    }
    m_recording = true;
    m_time      = 0.0f;
    return true;
}

void App::ApplyRecordingScript(float t)
{
    // 既定の状態
    m_useAS        = true;
    m_frustumCull  = true;
    m_coneCull     = true;
    m_meshletColor = true;
    m_lockCulling  = false;
    m_gridSize     = 10;

    // カメラ: ゆっくり周回する。21 秒からは格子の中まで近づいてカリング用カメラを固定し、
    // 24 秒から描画カメラだけを大きく引いて、視野の外が切り取られている様子を外から見る。
    const float in  = SmoothStep(21.0f, 23.0f, t) * (1.0f - SmoothStep(30.0f, 32.5f, t));
    const float out = SmoothStep(24.0f, 27.5f, t) * (1.0f - SmoothStep(30.0f, 32.5f, t));
    m_yaw      = 0.6f + 0.06f * t + 1.1f * out;
    m_pitch    = 0.35f - 0.15f * in + 0.75f * out;
    m_distance = 24.0f - 14.0f * in + 32.0f * out;

    if (t < 6.0f)
    {
        m_caption = L"AS + MS（視錐台カリング + 背面カリング）";
    }
    else if (t < 11.0f)
    {
        m_coneCull = false;
        m_caption  = L"背面（法線コーン）カリング OFF";
    }
    else if (t < 16.0f)
    {
        m_frustumCull = false;
        m_caption     = L"視錐台カリング OFF";
    }
    else if (t < 21.0f)
    {
        m_useAS   = false;
        m_caption = L"AS を省略（MS のみ・カリングなし）";
    }
    else if (t < 30.0f)
    {
        // 23.5 秒の時点のカメラでカリングを固定し、描画カメラだけを引いて外から見る
        if (t >= 23.5f)
        {
            m_lockCulling = true;
        }
        m_caption = L"カリング用カメラを固定して外から見る";
    }
    else
    {
        m_meshletColor = false;
        m_caption      = L"メッシュレットの濃淡表示 OFF";
    }
}

void App::CaptureRecordedFrame()
{
    // RGBA (行ピッチ付き) → BGRA (詰めて並べる)
    void*       mapped = nullptr;
    D3D12_RANGE range{ 0, static_cast<SIZE_T>(m_capturePitch) * m_height };
    ThrowIfFailed(m_captureReadback->Map(0, &range, &mapped), "Map(Capture)");
    for (UINT y = 0; y < m_height; ++y)
    {
        const uint8_t* src = static_cast<const uint8_t*>(mapped) + static_cast<size_t>(y) * m_capturePitch;
        uint8_t*       dst = m_captureBgra.data() + static_cast<size_t>(y) * m_width * 4;
        for (UINT x = 0; x < m_width; ++x)
        {
            dst[x * 4 + 0] = src[x * 4 + 2];
            dst[x * 4 + 1] = src[x * 4 + 1];
            dst[x * 4 + 2] = src[x * 4 + 0];
            dst[x * 4 + 3] = 255;
        }
    }
    D3D12_RANGE noWrite{ 0, 0 };
    m_captureReadback->Unmap(0, &noWrite);

    const float t = m_recordFrame / 30.0f;

    // 静止画はキャプションなしで保存
    if (!m_stillsDir.empty())
    {
        for (const StillShot& s : kStills)
        {
            if (m_recordFrame == static_cast<UINT>(s.time * 30.0f + 0.5f))
            {
                SaveBmp(m_stillsDir + L"\\" + s.name + L".bmp", m_captureBgra.data(), m_width, m_height);
            }
        }
    }

    // 2 行目: 統計 (このフレームの 2 フレーム前の値)
    const UINT64 totalTris = static_cast<UINT64>(m_triangleCount) * m_gridSize * m_gridSize * m_gridSize;
    wchar_t      line2[160];
    if (m_statsSupported && m_recordFrame >= kFrameCount)
    {
        const double ratio = 100.0 * static_cast<double>(m_lastStats.MSPrimitives) / static_cast<double>(totalTris);
        swprintf_s(line2, L"MS が出力した三角形：%.1f%%（%llu / %llu）", ratio,
                   static_cast<unsigned long long>(m_lastStats.MSPrimitives), static_cast<unsigned long long>(totalTris));
    }
    else
    {
        swprintf_s(line2, L"総三角形 %llu", static_cast<unsigned long long>(totalTris));
    }
    DrawCaption(m_captureBgra.data(), m_width, m_height, m_caption.c_str(), line2);
    if (!m_stillsDir.empty() && m_recordFrame == 30)
    {
        SaveBmp(m_stillsDir + L"\\poster.bmp", m_captureBgra.data(), m_width, m_height);
    }
    m_recorder.WriteFrame(m_captureBgra.data());

    ++m_recordFrame;
    if (t + 1.0f / 30.0f >= kRecordSeconds)
    {
        m_recorder.Close();
        m_recording = false;
        PostMessageW(m_hwnd, WM_CLOSE, 0, 0);
    }
}

void App::ReadPipelineStatistics()
{
    // このフレームインデックスの GPU 処理は MoveToNextFrame で完了待ち済みなので読み出せる
    if (!m_statsSupported || !m_queryValid[m_frameIndex])
    {
        return;
    }
    const SIZE_T offset = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) * m_frameIndex;
    D3D12_RANGE  range{ offset, offset + sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) };
    void*        mapped = nullptr;
    if (SUCCEEDED(m_queryReadback->Map(0, &range, &mapped)))
    {
        memcpy(&m_lastStats, static_cast<uint8_t*>(mapped) + offset, sizeof(m_lastStats));
        D3D12_RANGE noWrite{ 0, 0 };
        m_queryReadback->Unmap(0, &noWrite);
    }
}

void App::MoveToNextFrame()
{
    const UINT64 value = m_nextFenceValue++;
    ThrowIfFailed(m_queue->Signal(m_fence.Get(), value), "Signal");
    m_fenceValues[m_frameIndex] = value;

    m_frameIndex = m_swapChain->GetCurrentBackBufferIndex();
    if (m_fence->GetCompletedValue() < m_fenceValues[m_frameIndex])
    {
        ThrowIfFailed(m_fence->SetEventOnCompletion(m_fenceValues[m_frameIndex], m_fenceEvent), "SetEventOnCompletion");
        WaitForSingleObject(m_fenceEvent, INFINITE);
    }
}

void App::WaitForGpu()
{
    const UINT64 value = m_nextFenceValue++;
    ThrowIfFailed(m_queue->Signal(m_fence.Get(), value), "Signal");
    ThrowIfFailed(m_fence->SetEventOnCompletion(value, m_fenceEvent), "SetEventOnCompletion");
    WaitForSingleObject(m_fenceEvent, INFINITE);
    for (auto& v : m_fenceValues)
    {
        v = value;
    }
}

void App::UpdateTitle(float dt)
{
    m_titleTimer += dt;
    ++m_titleFrames;
    if (m_titleTimer < 0.5f)
    {
        return;
    }

    const float  fps       = m_titleFrames / m_titleTimer;
    const UINT   instances = m_gridSize * m_gridSize * m_gridSize;
    const UINT64 totalTris = static_cast<UINT64>(m_triangleCount) * instances;

    wchar_t drawn[128];
    if (m_statsSupported)
    {
        const double ratio = totalTris ? 100.0 * static_cast<double>(m_lastStats.MSPrimitives) / static_cast<double>(totalTris) : 0.0;
        swprintf_s(drawn, L"MS出力三角形 %llu / %llu (%.1f%%)",
                   static_cast<unsigned long long>(m_lastStats.MSPrimitives),
                   static_cast<unsigned long long>(totalTris), ratio);
    }
    else
    {
        swprintf_s(drawn, L"総三角形 %llu", static_cast<unsigned long long>(totalTris));
    }

    wchar_t title[512];
    swprintf_s(title,
               L"DX12 Amplification Shader | %s | %.0f fps | %u instances | %s | Frustum[F]:%s Cone[B]:%s Lock[L]:%s",
               m_useAS ? L"AS + MS" : L"MS only (AS省略)", fps, instances, drawn,
               m_frustumCull ? L"ON" : L"OFF", m_coneCull ? L"ON" : L"OFF", m_lockCulling ? L"ON" : L"OFF");
    SetWindowTextW(m_hwnd, title);

    m_titleTimer  = 0.0f;
    m_titleFrames = 0;
}

// ----------------------------------------------------------------------
// 入力
// ----------------------------------------------------------------------
void App::OnResize(UINT width, UINT height)
{
    if (width == 0 || height == 0)
    {
        m_width = m_height = 0; // 最小化中は描画しない
        return;
    }
    if (width == m_width && height == m_height)
    {
        return;
    }
    m_width         = width;
    m_height        = height;
    m_resizePending = (m_swapChain != nullptr);
}

void App::OnKeyDown(WPARAM key)
{
    switch (key)
    {
    case 'A':         m_useAS        = !m_useAS;        break;
    case 'F':         m_frustumCull  = !m_frustumCull;  break;
    case 'B':         m_coneCull     = !m_coneCull;     break;
    case 'C':         m_meshletColor = !m_meshletColor; break;
    case 'L':         m_lockCulling  = !m_lockCulling;  break;
    case VK_SPACE:    m_paused       = !m_paused;       break;
    case VK_OEM_PLUS:
    case VK_ADD:      m_gridSize = std::min(m_gridSize + 1, kMaxGridSize); break;
    case VK_OEM_MINUS:
    case VK_SUBTRACT: m_gridSize = std::max(m_gridSize - 1, 1u); break;
    case VK_ESCAPE:   PostMessageW(m_hwnd, WM_CLOSE, 0, 0); break;
    default: break;
    }
}

void App::OnMouseMove(int x, int y, bool leftDown)
{
    if (leftDown && m_dragging)
    {
        m_yaw   += (x - m_lastMouseX) * 0.005f;
        m_pitch += (y - m_lastMouseY) * 0.005f;
        m_pitch  = std::clamp(m_pitch, -1.5f, 1.5f);
    }
    m_dragging   = leftDown;
    m_lastMouseX = x;
    m_lastMouseY = y;
}

void App::OnMouseWheel(int delta)
{
    m_distance *= (delta > 0) ? 0.9f : 1.1f;
    m_distance  = std::clamp(m_distance, 1.0f, 150.0f);
}

// ----------------------------------------------------------------------
// ウィンドウ
// ----------------------------------------------------------------------
namespace
{
    App* g_app = nullptr;

    LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_SIZE:
            if (g_app) g_app->OnResize(LOWORD(lParam), HIWORD(lParam));
            return 0;
        case WM_KEYDOWN:
            if (g_app && !(lParam & (1 << 30))) g_app->OnKeyDown(wParam); // キーリピートは無視
            return 0;
        case WM_MOUSEMOVE:
            if (g_app) g_app->OnMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), (wParam & MK_LBUTTON) != 0);
            return 0;
        case WM_LBUTTONDOWN:
            SetCapture(hwnd);
            if (g_app) g_app->OnMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), true);
            return 0;
        case WM_LBUTTONUP:
            ReleaseCapture();
            if (g_app) g_app->OnMouseMove(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), false);
            return 0;
        case WM_MOUSEWHEEL:
            if (g_app) g_app->OnMouseWheel(GET_WHEEL_DELTA_WPARAM(wParam));
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }
}

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int nCmdShow)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = hInstance;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = L"DX12AmplificationShaderWindow";
    RegisterClassExW(&wc);

    RECT rc{ 0, 0, 1280, 720 };
    AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"DX12 Amplification Shader", WS_OVERLAPPEDWINDOW,
                                CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                                nullptr, nullptr, hInstance, nullptr);

    App app;
    int exitCode = 0;
    try
    {
        if (!app.Initialize(hwnd))
        {
            DestroyWindow(hwnd);
            return 1;
        }
        g_app = &app;
        ShowWindow(hwnd, nCmdShow);

        // 起動オプション: --record <out.mp4> [--stills <dir>]
        int     argc = 0;
        LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
        std::wstring recordPath, stillsDir;
        for (int i = 1; i + 1 < argc; ++i)
        {
            if (wcscmp(argv[i], L"--record") == 0) recordPath = argv[i + 1];
            if (wcscmp(argv[i], L"--stills") == 0) stillsDir = argv[i + 1];
        }
        LocalFree(argv);
        if (!recordPath.empty() && !app.StartRecording(recordPath, stillsDir))
        {
            throw std::runtime_error("Failed to start video recording (Media Foundation)");
        }

        MSG msg{};
        while (msg.message != WM_QUIT)
        {
            if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            else
            {
                app.Tick();
            }
        }
        exitCode = static_cast<int>(msg.wParam);
    }
    catch (const std::exception& e)
    {
        g_app = nullptr;
        MessageBoxA(hwnd, e.what(), "DX12 Amplification Shader - Error", MB_ICONERROR | MB_OK);
        exitCode = 1;
    }

    g_app = nullptr;
    app.Shutdown();
    return exitCode;
}
