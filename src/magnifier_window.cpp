#include "magnifier_window.h"

#include "capture_engine.h"
#include "monitor_manager.h"
#include "resource.h"
#include "system_pointer.h"

#include <dwmapi.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>

#include "logger.h"

namespace {
constexpr wchar_t kMagnifierWindowClass[] = L"ElectronicMagnifierWindow";

// Указатель в системе сменился, а новой формы от захвата экрана ещё нет: столько ждём её,
// прежде чем взять форму запасным путём (через GDI). Обычно новая форма приходит со следующим
// же кадром.
constexpr ULONGLONG kPointerShapeGraceMs = 150;
// Как часто повторять чтение указателя через GDI, если оно не удалось.
constexpr ULONGLONG kPointerGdiRetryMs = 500;
constexpr float kMinPointerScale = 0.5f;
constexpr float kMaxPointerScale = 8.0f;

// Сторона плашки на экране высотой 1080 точек. На экранах крупнее (4K, 8K) плашка растёт
// вместе с экраном и занимает ту же его долю; меньше этого размера она не становится.
constexpr int kBadgeBaseSide = 400;
constexpr int kBadgeBaseScreen = 1080;
constexpr int kBadgeMaxSide = 4096;
constexpr int kBadgeMinFont = 12;
}

MagnifierWindow::MagnifierWindow() = default;
MagnifierWindow::~MagnifierWindow() {
    Shutdown();
}

bool MagnifierWindow::Initialize(HWND parent, ID3D11Device* device, ID3D11DeviceContext* context) {
    device_ = device;
    context_ = context;

    WNDCLASSEXW cls{};
    cls.cbSize = sizeof(cls);
    cls.lpfnWndProc = &MagnifierWindow::WindowProc;
    cls.hInstance = GetModuleHandleW(nullptr);
    cls.lpszClassName = kMagnifierWindowClass;
    cls.hIcon = LoadIconW(cls.hInstance, MAKEINTRESOURCEW(IDI_APP_ICON));
    cls.hIconSm = cls.hIcon;
    RegisterClassExW(&cls);

    hwnd_ = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        kMagnifierWindowClass,
        L"",
        WS_POPUP,
        0, 0, 100, 100,
        parent,
        nullptr,
        GetModuleHandleW(nullptr),
        this);

    if (!hwnd_) {
        return false;
    }

    SetWindowLongW(hwnd_, GWL_STYLE, WS_POPUP);
    SetWindowLongW(hwnd_, GWL_EXSTYLE, WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED);
    MARGINS margins{ -1 };
    DwmExtendFrameIntoClientArea(hwnd_, &margins);

    if (!CreateSwapChain()) {
        return false;
    }

    if (!CreatePipeline()) {
        return false;
    }

    ResizeIfNeeded();
    return true;
}

void MagnifierWindow::Shutdown() {
    rtv_.Reset();
    if (context_) {
        // Контекст рисования ещё держит привязанными буферы окна и текстуры: отпускаем их.
        context_->ClearState();
        context_->Flush();
    }
    swap_chain_.Reset();
    sampler_.Reset();
    overlay_texture_.Reset();
    overlay_srv_.Reset();
    status_overlay_texture_.Reset();
    status_overlay_srv_.Reset();
    status_overlay_expire_tick_ = 0;

    pointer_color_srv_.Reset();
    pointer_invert_srv_.Reset();
    pointer_texture_source_ = PointerSource::None;
    pointer_texture_serial_ = 0;
    pointer_stale_serial_ = 0;
    pointer_grace_active_ = false;
    gdi_cursor_ = nullptr;
    gdi_valid_ = false;

    vertex_buffer_.Reset();
    pointer_vertex_buffer_.Reset();
    index_buffer_.Reset();
    constant_buffer_.Reset();
    blend_state_.Reset();
    invert_blend_state_.Reset();
    vertex_shader_.Reset();
    pixel_shader_.Reset();
    input_layout_.Reset();

    if (hwnd_) {
        DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }

    context_.Reset();
    device_.Reset();
}

bool MagnifierWindow::AttachToMonitor(const MonitorInfo& monitor) {
    attached_monitor_ = monitor.handle;
    if (!hwnd_) {
        return false;
    }

    SetWindowPos(hwnd_, HWND_TOPMOST,
        monitor.bounds.left,
        monitor.bounds.top,
        monitor.bounds.right - monitor.bounds.left,
        monitor.bounds.bottom - monitor.bounds.top,
        SWP_SHOWWINDOW | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    ResizeIfNeeded();
    return true;
}

bool MagnifierWindow::PresentFrame(const CaptureFrame& frame, const ViewState& state, const CapturedPointer& pointer) {
    if (!Render(frame, state, pointer, nullptr)) {
        return false;
    }

    const HRESULT hr = swap_chain_->Present(1, 0);
    overlay_dirty_ = false;
    if (FAILED(hr)) {
        Logger::Failure(L"Present: не удалось показать кадр на экране лупы", hr);
        return false;
    }
    return true;
}

bool MagnifierWindow::RenderToPixels(const CaptureFrame& frame, const ViewState& state, const CapturedPointer& pointer,
    const PointerLayers* pointer_override, std::vector<uint32_t>& pixels, SIZE& size) {
    if (!Render(frame, state, pointer, pointer_override)) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Texture2D> back_buffer;
    if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) {
        return false;
    }

    D3D11_TEXTURE2D_DESC desc{};
    back_buffer->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> copy;
    if (FAILED(device_->CreateTexture2D(&desc, nullptr, &copy))) {
        return false;
    }
    context_->CopyResource(copy.Get(), back_buffer.Get());

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(copy.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
        return false;
    }
    const size_t width = desc.Width;
    const size_t height = desc.Height;
    pixels.resize(width * height);
    for (size_t y = 0; y < height; ++y) {
        std::memcpy(pixels.data() + y * width,
            static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch, width * sizeof(uint32_t));
    }
    context_->Unmap(copy.Get(), 0);

    size.cx = static_cast<LONG>(desc.Width);
    size.cy = static_cast<LONG>(desc.Height);
    return true;
}

bool MagnifierWindow::Render(const CaptureFrame& frame, const ViewState& state, const CapturedPointer& pointer,
    const PointerLayers* pointer_override) {
    pointer_grace_active_ = false;
    if (!swap_chain_ || !frame.texture) {
        return false;
    }

    ResizeIfNeeded();
    if (!rtv_) {
        return false;
    }
    view_state_ = state;

    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    D3D11_TEXTURE2D_DESC desc{};
    frame.texture->GetDesc(&desc);

    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = desc.Format;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MipLevels = 1;

    if (FAILED(device_->CreateShaderResourceView(frame.texture, &srv_desc, &srv))) {
        return false;
    }

    float tex_width = static_cast<float>(desc.Width);
    float tex_height = static_cast<float>(desc.Height);
    float left = static_cast<float>(state.source_region.left) / tex_width;
    float top = static_cast<float>(state.source_region.top) / tex_height;
    float width = static_cast<float>(state.source_region.right - state.source_region.left) / tex_width;
    float height = static_cast<float>(state.source_region.bottom - state.source_region.top) / tex_height;

    struct ViewConstants {
        float uv_rect[4];
        float render_flags[4];
    } constants{};
    constants.uv_rect[0] = left;
    constants.uv_rect[1] = top;
    constants.uv_rect[2] = width;
    constants.uv_rect[3] = height;
    constants.render_flags[0] = state.invert_colors ? 1.0f : 0.0f;
    constants.render_flags[1] = 0.0f;
    constants.render_flags[2] = 0.0f;
    constants.render_flags[3] = 0.0f;

    context_->UpdateSubresource(constant_buffer_.Get(), 0, nullptr, &constants, 0, 0);

    FLOAT clear[4] = {0, 0, 0, 1};
    context_->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
    context_->ClearRenderTargetView(rtv_.Get(), clear);

    D3D11_VIEWPORT viewport{};
    viewport.TopLeftX = 0;
    viewport.TopLeftY = 0;
    viewport.Width = static_cast<FLOAT>(window_size_.cx);
    viewport.Height = static_cast<FLOAT>(window_size_.cy);
    viewport.MinDepth = 0.0f;
    viewport.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &viewport);

    UINT stride = sizeof(float) * 5;
    UINT offset = 0;
    ID3D11Buffer* vertex_buffers[] = { vertex_buffer_.Get() };
    context_->IASetVertexBuffers(0, 1, vertex_buffers, &stride, &offset);
    context_->IASetIndexBuffer(index_buffer_.Get(), DXGI_FORMAT_R32_UINT, 0);
    context_->IASetInputLayout(input_layout_.Get());
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    context_->VSSetShader(vertex_shader_.Get(), nullptr, 0);
    context_->PSSetShader(pixel_shader_.Get(), nullptr, 0);
    context_->PSSetShaderResources(0, 1, srv.GetAddressOf());
    context_->PSSetSamplers(0, 1, sampler_.GetAddressOf());
    context_->VSSetConstantBuffers(0, 1, constant_buffer_.GetAddressOf());
    context_->PSSetConstantBuffers(0, 1, constant_buffer_.GetAddressOf());

    context_->DrawIndexed(6, 0, 0);

    bool pointer_ready = false;
    if (pointer_override) {
        // Проверочный режим: рисуем заданный указатель, не спрашивая систему.
        pointer_texture_source_ = PointerSource::None;
        pointer_ready = BuildPointerTextures(*pointer_override,
            pointer_override->HasInvert() && !pointer.drawn_by_system);
    } else if (state.cursor_visible) {
        pointer_ready = PreparePointer(pointer);
    }
    if (pointer_ready) {
        DrawPointer(state);
    }

    ExpireOverlays();
    DrawLayoutOverlay();
    return true;
}

bool MagnifierWindow::NeedsRedraw() const {
    if (overlay_dirty_) {
        return true;
    }
    const ULONGLONG now = GetTickCount64();
    if (overlay_srv_ && overlay_expire_tick_ != 0 && now >= overlay_expire_tick_) {
        return true;
    }
    if (status_overlay_srv_ && status_overlay_expire_tick_ != 0 && now >= status_overlay_expire_tick_) {
        return true;
    }
    // Форма указателя устарела, а новая от захвата экрана так и не пришла: пора перерисовать
    // кадр с указателем, взятым запасным путём.
    if (pointer_grace_active_ && now - pointer_stale_tick_ >= kPointerShapeGraceMs) {
        return true;
    }
    return false;
}

void MagnifierWindow::ExpireOverlays() {
    const ULONGLONG now = GetTickCount64();
    if (overlay_srv_ && overlay_expire_tick_ != 0 && now >= overlay_expire_tick_) {
        overlay_srv_.Reset();
        overlay_texture_.Reset();
        overlay_expire_tick_ = 0;
    }
    if (status_overlay_srv_ && status_overlay_expire_tick_ != 0 && now >= status_overlay_expire_tick_) {
        status_overlay_srv_.Reset();
        status_overlay_texture_.Reset();
        status_overlay_expire_tick_ = 0;
    }
}

LRESULT CALLBACK MagnifierWindow::WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    if (msg == WM_NCCREATE) {
        auto create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        auto self = static_cast<MagnifierWindow*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }

    auto self = reinterpret_cast<MagnifierWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        if (msg == WM_SIZE) {
            self->ResizeIfNeeded();
        }
    }

    if (msg == WM_CLOSE) {
        // Окно лупы закрывает только сама программа (DestroyWindow). Иначе случайное Alt+F4,
        // пока окно активно, оставило бы экран лупы пустым при «работающей» лупе.
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wparam, lparam);
}

bool MagnifierWindow::CreateSwapChain() {
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&dxgi_device)))) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dxgi_device->GetAdapter(&adapter))) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
    if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory)))) {
        return false;
    }

    RECT rect{};
    GetClientRect(hwnd_, &rect);
    window_size_.cx = rect.right - rect.left;
    window_size_.cy = rect.bottom - rect.top;

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = window_size_.cx;
    desc.Height = window_size_.cy;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;

    if (FAILED(factory->CreateSwapChainForHwnd(device_.Get(), hwnd_, &desc, nullptr, nullptr, &swap_chain_))) {
        Logger::Error(L"CreateSwapChainForHwnd failed");
        return false;
    }

    factory->MakeWindowAssociation(hwnd_, DXGI_MWA_NO_ALT_ENTER);

    return true;
}

bool MagnifierWindow::CreatePipeline() {
    static const char* kVertexShader = R"(
        struct VSInput {
            float3 position : POSITION;
            float2 uv : TEXCOORD0;
        };
        struct VSOutput {
            float4 position : SV_POSITION;
            float2 uv : TEXCOORD0;
        };
        cbuffer ViewConstants : register(b0) {
            float4 uv_rect;
            float4 render_flags;
        };
        VSOutput main(VSInput input) {
            VSOutput output;
            output.position = float4(input.position, 1.0);
            output.uv = uv_rect.xy + input.uv * uv_rect.zw;
            return output;
        }
    )";

    static const char* kPixelShader = R"(
        Texture2D source_tex : register(t0);
        SamplerState linear_sampler : register(s0);
        cbuffer ViewConstants : register(b0) {
            float4 uv_rect;
            float4 render_flags;
        };
        struct PSInput {
            float4 position : SV_POSITION;
            float2 uv : TEXCOORD0;
        };
        float4 main(PSInput input) : SV_TARGET {
            float4 color = source_tex.Sample(linear_sampler, input.uv);
            if (render_flags.x > 0.5f) {
                color.rgb = 1.0f - color.rgb;
            }
            return color;
        }
    )";

    Microsoft::WRL::ComPtr<ID3DBlob> vs_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> ps_blob;
    Microsoft::WRL::ComPtr<ID3DBlob> errors;

    if (FAILED(D3DCompile(kVertexShader, strlen(kVertexShader), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vs_blob, &errors))) {
        if (errors) {
            Logger::Error(std::wstring(L"VS compile error"));
        }
        return false;
    }

    if (FAILED(D3DCompile(kPixelShader, strlen(kPixelShader), nullptr, nullptr, nullptr, "main", "ps_5_0", 0, 0, &ps_blob, &errors))) {
        if (errors) {
            Logger::Error(std::wstring(L"PS compile error"));
        }
        return false;
    }

    if (FAILED(device_->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &vertex_shader_))) {
        return false;
    }
    if (FAILED(device_->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &pixel_shader_))) {
        return false;
    }

    D3D11_INPUT_ELEMENT_DESC layout[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0},
    };

    if (FAILED(device_->CreateInputLayout(layout, ARRAYSIZE(layout), vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), &input_layout_))) {
        return false;
    }

    struct Vertex {
        float position[3];
        float uv[2];
    };
    Vertex vertices[] = {
        {{-1.f, -1.f, 0.f}, {0.f, 1.f}},
        {{-1.f,  1.f, 0.f}, {0.f, 0.f}},
        {{ 1.f, -1.f, 0.f}, {1.f, 1.f}},
        {{ 1.f,  1.f, 0.f}, {1.f, 0.f}},
    };

    UINT indices[] = {0, 1, 2, 2, 1, 3};

    D3D11_BUFFER_DESC vb_desc{};
    vb_desc.ByteWidth = sizeof(vertices);
    vb_desc.Usage = D3D11_USAGE_IMMUTABLE;
    vb_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;

    D3D11_SUBRESOURCE_DATA vb_data{};
    vb_data.pSysMem = vertices;

    if (FAILED(device_->CreateBuffer(&vb_desc, &vb_data, &vertex_buffer_))) {
        return false;
    }

    D3D11_BUFFER_DESC ib_desc{};
    ib_desc.ByteWidth = sizeof(indices);
    ib_desc.Usage = D3D11_USAGE_IMMUTABLE;
    ib_desc.BindFlags = D3D11_BIND_INDEX_BUFFER;

    D3D11_SUBRESOURCE_DATA ib_data{};
    ib_data.pSysMem = indices;

    if (FAILED(device_->CreateBuffer(&ib_desc, &ib_data, &index_buffer_))) {
        return false;
    }

    D3D11_BUFFER_DESC cb_desc{};
    cb_desc.ByteWidth = sizeof(float) * 8;
    cb_desc.Usage = D3D11_USAGE_DEFAULT;
    cb_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    if (FAILED(device_->CreateBuffer(&cb_desc, nullptr, &constant_buffer_))) {
        return false;
    }

    D3D11_SAMPLER_DESC sampler_desc{};
    sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler_desc.AddressU = sampler_desc.AddressV = sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;

    if (FAILED(device_->CreateSamplerState(&sampler_desc, &sampler_))) {
        return false;
    }

    D3D11_BUFFER_DESC pointer_vb_desc{};
    pointer_vb_desc.ByteWidth = sizeof(Vertex) * 4;
    pointer_vb_desc.Usage = D3D11_USAGE_DYNAMIC;
    pointer_vb_desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    pointer_vb_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(device_->CreateBuffer(&pointer_vb_desc, nullptr, &pointer_vertex_buffer_))) {
        return false;
    }

    // Обычное наложение. Цвет слоя уже умножен на его непрозрачность, поэтому
    // итог = слой + экран * (1 - непрозрачность слоя). При таком правиле увеличенные края
    // указателя остаются чистыми, без тёмной каймы.
    D3D11_BLEND_DESC blend_desc{};
    blend_desc.RenderTarget[0].BlendEnable = TRUE;
    blend_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
    blend_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    blend_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    blend_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    blend_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    blend_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    blend_desc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(device_->CreateBlendState(&blend_desc, &blend_state_))) {
        return false;
    }

    // Наложение «переворотом», как у текстового указателя Windows:
    // итог = слой * (1 - экран) + экран * (1 - слой). Белая точка слоя заменяет цвет экрана
    // на противоположный, чёрная ничего не меняет.
    D3D11_BLEND_DESC invert_desc{};
    invert_desc.RenderTarget[0].BlendEnable = TRUE;
    invert_desc.RenderTarget[0].SrcBlend = D3D11_BLEND_INV_DEST_COLOR;
    invert_desc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_COLOR;
    invert_desc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    invert_desc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
    invert_desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    invert_desc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    invert_desc.RenderTarget[0].RenderTargetWriteMask =
        D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
    if (FAILED(device_->CreateBlendState(&invert_desc, &invert_blend_state_))) {
        return false;
    }

    return true;
}

void MagnifierWindow::ResizeIfNeeded() {
    if (!swap_chain_) {
        return;
    }

    RECT rect{};
    GetClientRect(hwnd_, &rect);
    SIZE new_size{
        rect.right - rect.left,
        rect.bottom - rect.top
    };

    if (new_size.cx <= 0 || new_size.cy <= 0) {
        return;
    }

    if (window_size_.cx == new_size.cx && window_size_.cy == new_size.cy && rtv_) {
        return;
    }

    // Буферы нельзя менять, пока на них кто-то ссылается, в том числе контекст рисования.
    if (context_) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
    }
    rtv_.Reset();

    window_size_ = new_size;
    swap_chain_->ResizeBuffers(0, window_size_.cx, window_size_.cy, DXGI_FORMAT_UNKNOWN, 0);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> back_buffer;
    if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(&back_buffer)))) {
        return;
    }

    if (FAILED(device_->CreateRenderTargetView(back_buffer.Get(), nullptr, &rtv_))) {
        return;
    }
}

void MagnifierWindow::SetPointerScale(float scale) {
    if (!(scale >= kMinPointerScale)) { // сюда же попадает «не число»
        scale = scale > 0.0f ? kMinPointerScale : 1.0f;
    }
    pointer_scale_ = std::min(scale, kMaxPointerScale);
}

std::wstring MagnifierWindow::PointerDescription() const {
    std::wstring text = std::to_wstring(pointer_size_.cx) + L"x" + std::to_wstring(pointer_size_.cy);
    if (pointer_invert_srv_) {
        text += L", с переворотом цвета";
    } else if (pointer_texture_flat_) {
        text += L", переворот цвета заменён чёрным с белой каймой";
    }
    return text;
}

// Выбирает, какое изображение указателя рисовать, и готовит его текстуры.
//
// Основной источник — форма, которую Windows передаёт вместе с кадрами захвата экрана: это
// ровно тот указатель, который виден на рабочем экране, в его настоящем размере (в том числе
// увеличенный в «Специальных возможностях» и подогнанный под масштаб экрана). Запасной
// источник — чтение указателя через GDI: пока форма от захвата ещё не пришла или устарела.
bool MagnifierWindow::PreparePointer(const CapturedPointer& captured) {
    CURSORINFO cursor_info{};
    cursor_info.cbSize = sizeof(cursor_info);
    if (!GetCursorInfo(&cursor_info) || !(cursor_info.flags & CURSOR_SHOWING) || !cursor_info.hCursor) {
        return false;
    }

    const ULONGLONG now = GetTickCount64();

    const bool have_captured = captured.serial != 0 && !captured.layers.Empty();
    bool use_captured = false;
    if (have_captured) {
        if (captured.cursor == cursor_info.hCursor) {
            use_captured = true;
            pointer_stale_serial_ = 0;
        } else {
            // Указатель в системе уже другой. Новая форма обычно приходит со следующим кадром;
            // до тех пор рисуем прежнюю, чтобы указатель не мигал.
            if (pointer_stale_serial_ != captured.serial) {
                pointer_stale_serial_ = captured.serial;
                pointer_stale_tick_ = now;
            }
            use_captured = now - pointer_stale_tick_ < kPointerShapeGraceMs;
            pointer_grace_active_ = use_captured;
        }
    }

    const PointerLayers* layers = nullptr;
    PointerSource source = PointerSource::None;
    uint64_t serial = 0;
    if (use_captured) {
        layers = &captured.layers;
        source = PointerSource::Capture;
        serial = captured.serial;
    } else {
        if (gdi_cursor_ != cursor_info.hCursor || (!gdi_valid_ && now >= gdi_retry_tick_)) {
            gdi_cursor_ = cursor_info.hCursor;
            PointerLayers fresh;
            gdi_valid_ = ReadPointerWithGdi(cursor_info.hCursor, fresh);
            if (gdi_valid_) {
                gdi_layers_ = std::move(fresh);
                ++gdi_serial_;
            } else {
                gdi_retry_tick_ = now + kPointerGdiRetryMs;
            }
        }
        if (gdi_valid_) {
            layers = &gdi_layers_;
            source = PointerSource::Gdi;
            serial = gdi_serial_;
        } else if (have_captured) {
            // Прочитать указатель не удалось: устаревшая форма лучше, чем никакой.
            layers = &captured.layers;
            source = PointerSource::Capture;
            serial = captured.serial;
        }
    }
    if (!layers) {
        return false;
    }

    // Переворачивать цвет под указателем можно, только когда точно известно, что на самой
    // картинке указателя нет. Иначе второй переворот поверх первого вернул бы исходный цвет,
    // и указатель исчез бы. В сомнительном случае такие точки рисуются чёрными с белой каймой.
    const bool flatten = layers->HasInvert() && !captured.drawn_by_system;

    if (source != pointer_texture_source_ || serial != pointer_texture_serial_ ||
        flatten != pointer_texture_flat_ || !pointer_color_srv_) {
        if (!BuildPointerTextures(*layers, flatten)) {
            pointer_texture_source_ = PointerSource::None;
            return false;
        }
        pointer_texture_source_ = source;
        pointer_texture_serial_ = serial;
        pointer_texture_flat_ = flatten;
    }
    return true;
}

bool MagnifierWindow::BuildPointerTextures(const PointerLayers& layers, bool flatten) {
    pointer_color_srv_.Reset();
    pointer_invert_srv_.Reset();
    if (!device_ || layers.Empty()) {
        return false;
    }

    if (flatten && layers.HasInvert()) {
        // У получившегося изображения переворачивающих точек уже нет.
        const PointerLayers flat = FlattenInvert(layers);
        return BuildPointerTextures(flat, false);
    }

    const size_t count = static_cast<size_t>(layers.width) * static_cast<size_t>(layers.height);
    if (layers.color.size() != count || (layers.HasInvert() && layers.invert.size() != count)) {
        return false;
    }

    if (!CreatePixelTexture(layers.color.data(), layers.width, layers.height, pointer_color_srv_)) {
        return false;
    }
    if (layers.HasInvert() &&
        !CreatePixelTexture(layers.invert.data(), layers.width, layers.height, pointer_invert_srv_)) {
        pointer_color_srv_.Reset();
        return false;
    }

    pointer_size_.cx = layers.width;
    pointer_size_.cy = layers.height;
    pointer_hotspot_.x = layers.hotspot_x;
    pointer_hotspot_.y = layers.hotspot_y;
    return true;
}

bool MagnifierWindow::CreatePixelTexture(const uint32_t* pixels, int width, int height,
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = static_cast<UINT>(width);
    desc.Height = static_cast<UINT>(height);
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = pixels;
    data.SysMemPitch = static_cast<UINT>(width) * 4u;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(device_->CreateTexture2D(&desc, &data, &texture))) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> view;
    if (FAILED(device_->CreateShaderResourceView(texture.Get(), nullptr, &view))) {
        return false;
    }
    srv = view;
    return true;
}

void MagnifierWindow::DrawPointer(const ViewState& state) {
    if (!pointer_color_srv_ || !pointer_vertex_buffer_ || pointer_size_.cx <= 0 || pointer_size_.cy <= 0) {
        return;
    }

    const float view_width = static_cast<float>(state.source_region.right - state.source_region.left);
    const float view_height = static_cast<float>(state.source_region.bottom - state.source_region.top);
    if (view_width <= 0.0f || view_height <= 0.0f) {
        return;
    }

    // Во сколько раз показанная часть рабочего экрана увеличена на экране лупы. Указатель
    // рисуется в том же увеличении, что и картинка под ним: никаких размеров «в точках» здесь
    // нет, поэтому он выглядит одинаково на экранах любого разрешения, хоть 4K, хоть 8K.
    const float scale_x = static_cast<float>(window_size_.cx) / view_width;
    const float scale_y = static_cast<float>(window_size_.cy) / view_height;
    const float pointer_scale_x = scale_x * pointer_scale_;
    const float pointer_scale_y = scale_y * pointer_scale_;

    // Точка экрана лупы, на которую указывает указатель. Дополнительное увеличение
    // (pointer_scale_) растягивает изображение вокруг неё, так что она остаётся на месте.
    const float anchor_x = (state.cursor_x - static_cast<float>(state.source_region.left)) * scale_x;
    const float anchor_y = (state.cursor_y - static_cast<float>(state.source_region.top)) * scale_y;

    const float left_px = anchor_x - static_cast<float>(pointer_hotspot_.x) * pointer_scale_x;
    const float top_px = anchor_y - static_cast<float>(pointer_hotspot_.y) * pointer_scale_y;
    const float right_px = left_px + static_cast<float>(pointer_size_.cx) * pointer_scale_x;
    const float bottom_px = top_px + static_cast<float>(pointer_size_.cy) * pointer_scale_y;

    // Указатель целиком за краем показанной части экрана.
    if (right_px <= 0.0f || bottom_px <= 0.0f ||
        left_px >= static_cast<float>(window_size_.cx) ||
        top_px >= static_cast<float>(window_size_.cy)) {
        return;
    }

    if (pointer_invert_srv_) {
        DrawTexturedQuad(pointer_invert_srv_.Get(), invert_blend_state_.Get(), left_px, top_px, right_px, bottom_px);
    }
    DrawTexturedQuad(pointer_color_srv_.Get(), blend_state_.Get(), left_px, top_px, right_px, bottom_px);
}

void MagnifierWindow::DrawLayoutOverlay() {
    bool layout_drawn = false;

    if (overlay_srv_) {
        if (overlay_expire_tick_ != 0 && GetTickCount64() >= overlay_expire_tick_) {
            overlay_srv_.Reset();
            overlay_texture_.Reset();
            overlay_expire_tick_ = 0;
        } else if (window_size_.cx > 0 && window_size_.cy > 0) {
            float left_px = 0.0f;
            float right_px = std::min(static_cast<float>(overlay_size_.cx), static_cast<float>(window_size_.cx));
            float bottom_px = static_cast<float>(window_size_.cy);
            float top_px = std::max(0.0f, bottom_px - static_cast<float>(overlay_size_.cy));

            if (right_px > left_px && bottom_px > top_px) {
                DrawTexturedQuad(overlay_srv_.Get(), blend_state_.Get(), left_px, top_px, right_px, bottom_px);
                layout_drawn = true;
            }
        }
    }

    if (!layout_drawn) {
        DrawStatusOverlay();
    }
}

void MagnifierWindow::DrawStatusOverlay() {
    if (status_overlay_expire_tick_ != 0 && GetTickCount64() >= status_overlay_expire_tick_) {
        status_overlay_expire_tick_ = 0;
        status_overlay_srv_.Reset();
        status_overlay_texture_.Reset();
        return;
    }
    if (!status_overlay_srv_) {
        return;
    }
    if (window_size_.cx <= 0 || window_size_.cy <= 0) {
        return;
    }

    float left_px = 0.0f;
    float right_px = std::min(static_cast<float>(status_overlay_size_.cx), static_cast<float>(window_size_.cx));
    float bottom_px = static_cast<float>(window_size_.cy);
    float top_px = std::max(0.0f, bottom_px - static_cast<float>(status_overlay_size_.cy));

    if (right_px <= left_px || bottom_px <= top_px) {
        return;
    }

    DrawTexturedQuad(status_overlay_srv_.Get(), blend_state_.Get(), left_px, top_px, right_px, bottom_px);
}

void MagnifierWindow::DrawTexturedQuad(ID3D11ShaderResourceView* srv, ID3D11BlendState* blend,
    float left_px, float top_px, float right_px, float bottom_px) {
    if (!srv || !blend || !pointer_vertex_buffer_ || !context_ || !vertex_buffer_) {
        return;
    }

    if (window_size_.cx <= 0 || window_size_.cy <= 0) {
        return;
    }

    auto to_ndc_x = [this](float px) {
        return px / static_cast<float>(window_size_.cx) * 2.0f - 1.0f;
    };
    auto to_ndc_y = [this](float py) {
        return 1.0f - py / static_cast<float>(window_size_.cy) * 2.0f;
    };

    float left_ndc = to_ndc_x(left_px);
    float right_ndc = to_ndc_x(right_px);
    float top_ndc = to_ndc_y(top_px);
    float bottom_ndc = to_ndc_y(bottom_px);

    struct Vertex {
        float position[3];
        float uv[2];
    };

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(context_->Map(pointer_vertex_buffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        return;
    }

    auto* vertices = reinterpret_cast<Vertex*>(mapped.pData);
    vertices[0] = {{left_ndc, bottom_ndc, 0.0f}, {0.0f, 1.0f}};
    vertices[1] = {{left_ndc, top_ndc, 0.0f}, {0.0f, 0.0f}};
    vertices[2] = {{right_ndc, bottom_ndc, 0.0f}, {1.0f, 1.0f}};
    vertices[3] = {{right_ndc, top_ndc, 0.0f}, {1.0f, 0.0f}};

    context_->Unmap(pointer_vertex_buffer_.Get(), 0);

    UINT stride = sizeof(Vertex);
    UINT offset = 0;
    ID3D11Buffer* buffers[] = { pointer_vertex_buffer_.Get() };
    context_->IASetVertexBuffers(0, 1, buffers, &stride, &offset);
    context_->IASetIndexBuffer(index_buffer_.Get(), DXGI_FORMAT_R32_UINT, 0);

    struct ViewConstants {
        float uv_rect[4];
        float render_flags[4];
    } constants{};
    constants.uv_rect[0] = 0.0f;
    constants.uv_rect[1] = 0.0f;
    constants.uv_rect[2] = 1.0f;
    constants.uv_rect[3] = 1.0f;
    constants.render_flags[0] = 0.0f;
    constants.render_flags[1] = 0.0f;
    constants.render_flags[2] = 0.0f;
    constants.render_flags[3] = 0.0f;

    context_->UpdateSubresource(constant_buffer_.Get(), 0, nullptr, &constants, 0, 0);
    ID3D11ShaderResourceView* srv_ptr = srv;
    context_->PSSetShaderResources(0, 1, &srv_ptr);
    context_->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);

    context_->DrawIndexed(6, 0, 0);

    ID3D11ShaderResourceView* null_srv = nullptr;
    context_->PSSetShaderResources(0, 1, &null_srv);
    context_->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);

    UINT base_stride = sizeof(float) * 5;
    ID3D11Buffer* base_buffers[] = { vertex_buffer_.Get() };
    context_->IASetVertexBuffers(0, 1, base_buffers, &base_stride, &offset);
}

bool MagnifierWindow::CreateOverlayTexture(const std::wstring& text, const SIZE& target_size,
    Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture,
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv) {
    if (!device_) {
        return false;
    }

    if (text.empty()) {
        texture.Reset();
        srv.Reset();
        return true;
    }

    const int size = static_cast<int>(std::max<LONG>(1, std::min(target_size.cx, target_size.cy)));

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = size;
    bmi.bmiHeader.biHeight = -size;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC hdc = CreateCompatibleDC(nullptr);
    if (!hdc) {
        return false;
    }

    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(hdc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!dib || !bits) {
        if (dib) {
            DeleteObject(dib);
        }
        DeleteDC(hdc);
        return false;
    }

    HGDIOBJ old_bitmap = SelectObject(hdc, dib);

    HBRUSH brush = CreateSolidBrush(RGB(0, 0, 0));
    RECT rect{0, 0, size, size};
    FillRect(hdc, &rect, brush);
    DeleteObject(brush);

    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(255, 255, 255));

    std::vector<std::wstring> lines;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t next = text.find(L'\n', pos);
        if (next == std::wstring::npos) {
            lines.emplace_back(text.substr(pos));
            break;
        }
        lines.emplace_back(text.substr(pos, next - pos));
        pos = next + 1;
    }
    if (lines.empty()) {
        lines.emplace_back(text);
    }

    // Подбираем самый крупный шрифт, с которым текст помещается в плашку. Размеры перебираются
    // с шагом 2, начиная от стороны плашки, но не подряд: на экранах 4K и 8K плашка большая,
    // и перебор сотен размеров давал бы заметную задержку. Сначала примеряем один небольшой
    // размер, по нему вычисляем ожидаемый и уточняем его на шаг-другой в нужную сторону.
    int measured_width = 0;
    int measured_height = 0;
    auto fits = [&](int font_height) -> bool {
        measured_width = 0;
        measured_height = 0;
        HFONT test_font = CreateFontW(-font_height, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
            VARIABLE_PITCH, L"Segoe UI");
        if (!test_font) {
            return false;
        }
        HGDIOBJ old_font = SelectObject(hdc, test_font);
        TEXTMETRICW metrics{};
        bool ok = false;
        if (GetTextMetricsW(hdc, &metrics)) {
            int max_width = 0;
            for (const auto& line : lines) {
                SIZE extent{};
                if (!line.empty()) {
                    GetTextExtentPoint32W(hdc, line.c_str(), static_cast<int>(line.size()), &extent);
                }
                if (extent.cx > max_width) {
                    max_width = extent.cx;
                }
            }
            measured_width = max_width;
            measured_height = metrics.tmHeight * static_cast<int>(lines.size());
            ok = measured_width <= size && measured_height <= size;
        }
        SelectObject(hdc, old_font);
        DeleteObject(test_font);
        return ok;
    };

    // Самый мелкий из перебираемых размеров (той же чётности, что и сторона плашки).
    const int smallest = size > kBadgeMinFont ? kBadgeMinFont + ((size - kBadgeMinFont) & 1) : size;
    int candidate = size;
    const int probe = std::clamp(size / 4, kBadgeMinFont, 100);
    fits(probe);
    if (measured_width > 0 && measured_height > 0) {
        const double fit = std::min(static_cast<double>(size) / measured_width,
            static_cast<double>(size) / measured_height);
        const int estimate = static_cast<int>(probe * fit);
        if (estimate < size) {
            candidate = size - 2 * ((size - estimate + 1) / 2);
        }
    }
    candidate = std::clamp(candidate, smallest, size);

    int best_height = smallest;
    if (fits(candidate)) {
        while (candidate + 2 <= size && fits(candidate + 2)) {
            candidate += 2;
        }
        best_height = candidate;
    } else {
        for (candidate -= 2; candidate >= smallest; candidate -= 2) {
            if (fits(candidate)) {
                best_height = candidate;
                break;
            }
        }
    }

    HFONT final_font = CreateFontW(-best_height, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_OUTLINE_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        VARIABLE_PITCH, L"Segoe UI");
    if (final_font) {
        HGDIOBJ old_font = SelectObject(hdc, final_font);
        TEXTMETRICW metrics{};
        GetTextMetricsW(hdc, &metrics);
        int line_height = metrics.tmHeight;
        int total_height = line_height * static_cast<int>(lines.size());
        int y = (size - total_height) / 2;
        for (const auto& line : lines) {
            SIZE extent{};
            if (!line.empty()) {
                GetTextExtentPoint32W(hdc, line.c_str(), static_cast<int>(line.size()), &extent);
            } else {
                extent.cx = 0;
            }
            int x = (size - extent.cx) / 2;
            TextOutW(hdc, x, y, line.c_str(), static_cast<int>(line.size()));
            y += line_height;
        }
        SelectObject(hdc, old_font);
        DeleteObject(final_font);
    }

    size_t pitch = static_cast<size_t>(size) * 4;
    std::vector<uint8_t> pixel_data(pitch * size);
    std::memcpy(pixel_data.data(), bits, pixel_data.size());

    SelectObject(hdc, old_bitmap);
    DeleteObject(dib);
    DeleteDC(hdc);

    for (size_t i = 0; i < pixel_data.size(); i += 4) {
        pixel_data[i + 3] = 255;
    }

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = size;
    desc.Height = size;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    D3D11_SUBRESOURCE_DATA subresource{};
    subresource.pSysMem = pixel_data.data();
    subresource.SysMemPitch = static_cast<UINT>(pitch);

    Microsoft::WRL::ComPtr<ID3D11Texture2D> local_texture;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> local_srv;

    if (FAILED(device_->CreateTexture2D(&desc, &subresource, &local_texture))) {
        return false;
    }

    if (FAILED(device_->CreateShaderResourceView(local_texture.Get(), nullptr, &local_srv))) {
        return false;
    }

    texture = local_texture;
    srv = local_srv;
    return true;
}

// Сторона плашки в точках экрана лупы. Плашка занимает одну и ту же долю экрана при любом
// его разрешении: 400 точек на экране высотой 1080, 800 на 4K, 1600 на 8K.
int MagnifierWindow::BadgeSide() const {
    const long shorter = std::min(window_size_.cx, window_size_.cy);
    const long scaled = std::lround(static_cast<double>(shorter) * kBadgeBaseSide / kBadgeBaseScreen);
    return static_cast<int>(std::clamp<long>(scaled, kBadgeBaseSide, kBadgeMaxSide));
}

void MagnifierWindow::ShowLayoutOverlay(const std::wstring& text, ULONGLONG duration_ms) {
    overlay_dirty_ = true;
    if (text.empty() || duration_ms == 0) {
        overlay_srv_.Reset();
        overlay_texture_.Reset();
        overlay_expire_tick_ = 0;
        return;
    }

    const int side = BadgeSide();
    overlay_size_.cx = side;
    overlay_size_.cy = side;
    if (!CreateOverlayTexture(text, overlay_size_, overlay_texture_, overlay_srv_)) {
        overlay_srv_.Reset();
        overlay_texture_.Reset();
        return;
    }

    overlay_expire_tick_ = GetTickCount64() + duration_ms;
}

void MagnifierWindow::SetStatusBadge(const std::wstring& text, ULONGLONG duration_ms) {
    overlay_dirty_ = true;
    if (text.empty() || duration_ms == 0) {
        status_overlay_srv_.Reset();
        status_overlay_texture_.Reset();
        status_overlay_expire_tick_ = 0;
        return;
    }

    const int side = BadgeSide();
    status_overlay_size_.cx = side;
    status_overlay_size_.cy = side;
    if (!CreateOverlayTexture(text, status_overlay_size_, status_overlay_texture_, status_overlay_srv_)) {
        status_overlay_srv_.Reset();
        status_overlay_texture_.Reset();
        status_overlay_expire_tick_ = 0;
        return;
    }
    status_overlay_expire_tick_ = GetTickCount64() + duration_ms;
}
