// Draws camera frames into a window with Direct3D 11. Each frame is shown as
// soon as it arrives; the graphics card converts YUV to RGB and scales.
#pragma once
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_3.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstring>
#include <mutex>

using Microsoft::WRL::ComPtr;

struct FrameFormat {
    UINT width = 0, height = 0;
    bool yuy2 = false;      // otherwise NV12
    bool bt709 = false;     // otherwise BT.601
    bool fullRange = false; // otherwise 16-235
};

class Renderer {
public:
    explicit Renderer(HWND window) : hwnd(window) {}

    // Creates the Direct3D objects if needed, e.g. again after a driver reset.
    bool ensure() {
        std::lock_guard<std::mutex> hold(lock);
        if (swapChain && device->GetDeviceRemovedReason() == S_OK) return true;
        release();
        if (SUCCEEDED(create())) return true;
        release();
        return false;
    }

    // The device for hardware video decoding; null if this machine can't.
    ComPtr<ID3D11Device> videoDevice() {
        std::lock_guard<std::mutex> hold(lock);
        return canDecode ? device : nullptr;
    }

    // Draws a frame from ordinary memory. For NV12, `planeRows` is how many rows
    // the Y plane takes up, which can be more than the visible height.
    bool drawMemory(const FrameFormat& f, const BYTE* data, LONG pitch, UINT planeRows) {
        std::lock_guard<std::mutex> hold(lock);
        if (!swapChain) return false;
        if (!memoryLuma || !(memoryFormat.width == f.width && memoryFormat.height == f.height && memoryFormat.yuy2 == f.yuy2)) {
            memoryLuma.Reset(); memoryChroma.Reset(); memoryLumaView.Reset(); memoryChromaView.Reset();
            UINT halfW = (f.width + 1) / 2, halfH = (f.height + 1) / 2;
            // YUY2 packs Y,U,Y,V. Read as two-byte pixels it gives full-width Y;
            // read as four-byte pixels it gives half-width U and V.
            HRESULT a = f.yuy2 ? makeTexture(f.width, f.height, DXGI_FORMAT_R8G8_UNORM, memoryLuma, memoryLumaView)
                               : makeTexture(f.width, f.height, DXGI_FORMAT_R8_UNORM, memoryLuma, memoryLumaView);
            HRESULT b = f.yuy2 ? makeTexture(halfW, f.height, DXGI_FORMAT_R8G8B8A8_UNORM, memoryChroma, memoryChromaView)
                               : makeTexture(halfW, halfH, DXGI_FORMAT_R8G8_UNORM, memoryChroma, memoryChromaView);
            if (FAILED(a) || FAILED(b)) { memoryLuma.Reset(); return false; }
            memoryFormat = f;
        }
        bool ok;
        if (f.yuy2) {
            ok = upload(memoryLuma.Get(), data, pitch, f.width * 2, f.height) &&
                 upload(memoryChroma.Get(), data, pitch, (f.width + 1) / 2 * 4, f.height);
        } else {
            ok = upload(memoryLuma.Get(), data, pitch, f.width, f.height) &&
                 upload(memoryChroma.Get(), data + static_cast<ptrdiff_t>(pitch) * planeRows, pitch, (f.width + 1) / 2 * 2, (f.height + 1) / 2);
        }
        if (!ok) return false;
        return show(f, memoryLumaView, memoryChromaView, 1.0f, 1.0f);
    }

    // Draws an NV12 frame that is already on the graphics card.
    bool drawTexture(const FrameFormat& f, ID3D11Texture2D* source, UINT index) {
        std::lock_guard<std::mutex> hold(lock);
        if (!swapChain) return false;
        D3D11_TEXTURE2D_DESC from = {};
        source->GetDesc(&from);
        D3D11_TEXTURE2D_DESC have = {};
        if (gpuFrame) gpuFrame->GetDesc(&have);
        if (!gpuFrame || have.Width != from.Width || have.Height != from.Height) {
            gpuFrame.Reset(); gpuLumaView.Reset(); gpuChromaView.Reset();
            D3D11_TEXTURE2D_DESC want = {};
            want.Width = from.Width;
            want.Height = from.Height;
            want.MipLevels = 1;
            want.ArraySize = 1;
            want.Format = DXGI_FORMAT_NV12;
            want.SampleDesc.Count = 1;
            want.Usage = D3D11_USAGE_DEFAULT;
            want.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SHADER_RESOURCE_VIEW_DESC view = {};
            view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipLevels = 1;
            if (FAILED(device->CreateTexture2D(&want, nullptr, &gpuFrame))) return false;
            view.Format = DXGI_FORMAT_R8_UNORM;
            HRESULT a = device->CreateShaderResourceView(gpuFrame.Get(), &view, &gpuLumaView);
            view.Format = DXGI_FORMAT_R8G8_UNORM;
            HRESULT b = device->CreateShaderResourceView(gpuFrame.Get(), &view, &gpuChromaView);
            if (FAILED(a) || FAILED(b)) { gpuFrame.Reset(); return false; }
        }
        context->CopySubresourceRegion(gpuFrame.Get(), 0, 0, 0, 0, source, index, nullptr);
        return show(f, gpuLumaView, gpuChromaView, static_cast<float>(f.width) / from.Width, static_cast<float>(f.height) / from.Height);
    }

    // Redraws the last frame, for when the window is resized between frames.
    void redraw() {
        std::unique_lock<std::mutex> hold(lock, std::try_to_lock); // never make the window wait
        if (hold && swapChain && lastLuma) present();
    }

private:
    struct Constants {
        float yOffset, yScale, cScale, yuy2;
        float rv, gu, gv, bu;
        float uScale, vScale, uMax, vMax;
    };

    HWND hwnd;
    std::mutex lock;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain2> swapChain;
    ComPtr<ID3D11RenderTargetView> target;
    ComPtr<ID3D11VertexShader> vertexShader;
    ComPtr<ID3D11PixelShader> pixelShader;
    ComPtr<ID3D11SamplerState> sampler;
    ComPtr<ID3D11Buffer> constants;
    ComPtr<ID3D11Texture2D> memoryLuma, memoryChroma, gpuFrame;
    ComPtr<ID3D11ShaderResourceView> memoryLumaView, memoryChromaView, gpuLumaView, gpuChromaView, lastLuma, lastChroma;
    FrameFormat memoryFormat, lastFormat;
    UINT targetWidth = 0, targetHeight = 0;
    bool canDecode = false;

    void release() {
        if (context) context->ClearState();
        target.Reset();
        memoryLuma.Reset(); memoryChroma.Reset(); gpuFrame.Reset();
        memoryLumaView.Reset(); memoryChromaView.Reset(); gpuLumaView.Reset(); gpuChromaView.Reset();
        lastLuma.Reset(); lastChroma.Reset();
        vertexShader.Reset(); pixelShader.Reset(); sampler.Reset(); constants.Reset();
        swapChain.Reset();
        if (context) context->Flush(); // a window can only have one swap chain, so let go of it now
        context.Reset();
        device.Reset();
        targetWidth = targetHeight = 0;
        canDecode = false;
    }

    HRESULT create() {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
        auto tryDevice = [&](D3D_DRIVER_TYPE type, UINT flags) {
            return D3D11CreateDevice(nullptr, type, nullptr, flags, levels, ARRAYSIZE(levels), D3D11_SDK_VERSION, &device, nullptr, &context);
        };
        HRESULT hr = tryDevice(D3D_DRIVER_TYPE_HARDWARE, D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT);
        canDecode = SUCCEEDED(hr);
        if (FAILED(hr)) hr = tryDevice(D3D_DRIVER_TYPE_HARDWARE, D3D11_CREATE_DEVICE_BGRA_SUPPORT);
        if (FAILED(hr)) hr = tryDevice(D3D_DRIVER_TYPE_WARP, D3D11_CREATE_DEVICE_BGRA_SUPPORT);
        if (FAILED(hr)) return hr;

        // The video decoder uses the device from its own threads.
        ComPtr<ID3D11Multithread> multithread;
        if (SUCCEEDED(context.As(&multithread))) multithread->SetMultithreadProtected(TRUE);
        else canDecode = false;

        ComPtr<IDXGIDevice1> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        if (FAILED(hr = device.As(&dxgiDevice))) return hr;
        if (FAILED(hr = dxgiDevice->GetAdapter(&adapter))) return hr;
        if (FAILED(hr = adapter->GetParent(IID_PPV_ARGS(&factory)))) return hr;

        DXGI_SWAP_CHAIN_DESC1 desc = {};
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.Scaling = DXGI_SCALING_STRETCH;
        desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        desc.Width = desc.Height = 1; // resized to the window when first drawn
        ComPtr<IDXGISwapChain1> first;
        if (FAILED(hr = factory->CreateSwapChainForHwnd(device.Get(), hwnd, &desc, nullptr, nullptr, &first))) return hr;
        factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
        dxgiDevice->SetMaximumFrameLatency(1);
        if (FAILED(hr = first.As(&swapChain))) return hr;

        static const char shader[] = R"(
            cbuffer Constants : register(b0) {
                float yOffset, yScale, cScale, yuy2;
                float rv, gu, gv, bu;
                float2 uvScale, uvMax;
            };
            Texture2D luma : register(t0);
            Texture2D chroma : register(t1);
            SamplerState bilinear : register(s0);
            struct Vertex { float4 position : SV_POSITION; float2 uv : TEXCOORD0; };

            Vertex vs(uint id : SV_VertexID) {
                Vertex v;
                v.uv = float2((id << 1) & 2, id & 2);
                v.position = float4(v.uv * float2(2, -2) + float2(-1, 1), 0, 1);
                return v;
            }
            float4 ps(Vertex v) : SV_TARGET {
                float2 uv = min(v.uv * uvScale, uvMax);
                float y = (luma.Sample(bilinear, uv).r - yOffset) * yScale;
                float4 raw = chroma.Sample(bilinear, uv);
                float2 c = ((yuy2 > 0.5 ? raw.ga : raw.rg) - 128.0 / 255.0) * cScale;
                return float4(saturate(float3(y + rv * c.y, y - gu * c.x - gv * c.y, y + bu * c.x)), 1);
            })";
        ComPtr<ID3DBlob> vs, ps, errors;
        if (FAILED(hr = D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vs, &errors))) return report(hr, errors.Get());
        if (FAILED(hr = D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &ps, &errors))) return report(hr, errors.Get());
        if (FAILED(hr = device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertexShader))) return hr;
        if (FAILED(hr = device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixelShader))) return hr;

        D3D11_SAMPLER_DESC samplerDesc = {};
        samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
        if (FAILED(hr = device->CreateSamplerState(&samplerDesc, &sampler))) return hr;

        D3D11_BUFFER_DESC buffer = {};
        buffer.ByteWidth = sizeof(Constants);
        buffer.Usage = D3D11_USAGE_DEFAULT;
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        return device->CreateBuffer(&buffer, nullptr, &constants);
    }

    static HRESULT report(HRESULT hr, ID3DBlob* errors) {
        if (errors) OutputDebugStringA(static_cast<const char*>(errors->GetBufferPointer()));
        return hr;
    }

    HRESULT makeTexture(UINT width, UINT height, DXGI_FORMAT format, ComPtr<ID3D11Texture2D>& texture, ComPtr<ID3D11ShaderResourceView>& view) {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
        return FAILED(hr) ? hr : device->CreateShaderResourceView(texture.Get(), nullptr, &view);
    }

    bool upload(ID3D11Texture2D* texture, const BYTE* data, LONG pitch, UINT rowBytes, UINT rows) {
        D3D11_MAPPED_SUBRESOURCE map = {};
        if (FAILED(context->Map(texture, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return false;
        for (UINT y = 0; y < rows; y++)
            memcpy(static_cast<BYTE*>(map.pData) + static_cast<size_t>(y) * map.RowPitch, data + static_cast<ptrdiff_t>(y) * pitch, rowBytes);
        context->Unmap(texture, 0);
        return true;
    }

    bool show(const FrameFormat& f, const ComPtr<ID3D11ShaderResourceView>& luma, const ComPtr<ID3D11ShaderResourceView>& chroma, float uScale, float vScale) {
        const float kr = f.bt709 ? 0.2126f : 0.299f, kb = f.bt709 ? 0.0722f : 0.114f, kg = 1 - kr - kb;
        Constants c = {};
        c.yOffset = f.fullRange ? 0.0f : 16.0f / 255;
        c.yScale = f.fullRange ? 1.0f : 255.0f / 219;
        c.cScale = f.fullRange ? 1.0f : 255.0f / 224;
        c.yuy2 = f.yuy2 ? 1.0f : 0.0f;
        c.rv = 2 * (1 - kr);
        c.gu = 2 * (1 - kb) * kb / kg;
        c.gv = 2 * (1 - kr) * kr / kg;
        c.bu = 2 * (1 - kb);
        c.uScale = uScale;
        c.vScale = vScale;
        // Stay a chroma pixel inside the picture, so padding beyond it never shows.
        c.uMax = uScale < 1 ? uScale * (1 - 1.0f / f.width) : 1;
        c.vMax = vScale < 1 ? vScale * (1 - 1.0f / f.height) : 1;
        context->UpdateSubresource(constants.Get(), 0, nullptr, &c, 0, 0);
        lastFormat = f;
        lastLuma = luma;
        lastChroma = chroma;
        return present();
    }

    bool present() {
        RECT client = {};
        GetClientRect(hwnd, &client);
        UINT width = static_cast<UINT>(client.right), height = static_cast<UINT>(client.bottom);
        if (!width || !height) return true; // minimised
        if (!target || width != targetWidth || height != targetHeight) {
            context->OMSetRenderTargets(0, nullptr, nullptr);
            target.Reset();
            if (FAILED(swapChain->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0))) return false;
            ComPtr<ID3D11Texture2D> back;
            if (FAILED(swapChain->GetBuffer(0, IID_PPV_ARGS(&back)))) return false;
            if (FAILED(device->CreateRenderTargetView(back.Get(), nullptr, &target))) return false;
            targetWidth = width;
            targetHeight = height;
        }
        // Fit the picture inside the window, keeping its shape.
        float scale = std::min(static_cast<float>(width) / lastFormat.width, static_cast<float>(height) / lastFormat.height);
        D3D11_VIEWPORT viewport = {};
        viewport.Width = lastFormat.width * scale;
        viewport.Height = lastFormat.height * scale;
        viewport.TopLeftX = (width - viewport.Width) / 2;
        viewport.TopLeftY = (height - viewport.Height) / 2;
        viewport.MaxDepth = 1;

        const float black[] = {0, 0, 0, 1};
        context->ClearRenderTargetView(target.Get(), black);
        context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        context->RSSetViewports(1, &viewport);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vertexShader.Get(), nullptr, 0);
        context->PSSetShader(pixelShader.Get(), nullptr, 0);
        context->PSSetSamplers(0, 1, sampler.GetAddressOf());
        context->PSSetConstantBuffers(0, 1, constants.GetAddressOf());
        ID3D11ShaderResourceView* views[] = {lastLuma.Get(), lastChroma.Get()};
        context->PSSetShaderResources(0, 2, views);
        context->Draw(3, 0);
        ID3D11ShaderResourceView* none[] = {nullptr, nullptr};
        context->PSSetShaderResources(0, 2, none);
        // Interval 0: don't wait. Windows shows the newest frame at the next refresh, without tearing.
        return SUCCEEDED(swapChain->Present(0, 0));
    }
};
