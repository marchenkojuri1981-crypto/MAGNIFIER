#pragma once

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "pointer_layers.h"

struct MonitorInfo;
struct CaptureFrame;
struct CapturedPointer;

struct ViewState {
    RECT source_region{};
    float zoom{2.0f};
    bool cursor_visible{false};
    bool invert_colors{false};
    float cursor_x{0.0f};
    float cursor_y{0.0f};
};

// Откуда взято изображение указателя мыши, которое сейчас рисуется на лупе.
enum class PointerSource {
    None,    // указатель ещё не рисовался
    Capture, // форма пришла от Windows вместе с кадрами захвата экрана — основной путь
    Gdi,     // форма прочитана через GDI — запасной путь
};

class MagnifierWindow {
public:
    MagnifierWindow();
    ~MagnifierWindow();

    bool Initialize(HWND parent, ID3D11Device* device, ID3D11DeviceContext* context);
    void Shutdown();

    bool AttachToMonitor(const MonitorInfo& monitor);
    // Рисует кадр, указатель и плашки и показывает результат на экране лупы.
    // false — показать не удалось (окно не готово, сбой Direct3D): кадр стоит повторить.
    bool PresentFrame(const CaptureFrame& frame, const ViewState& state, const CapturedPointer& pointer);
    void ShowLayoutOverlay(const std::wstring& text, ULONGLONG duration_ms);
    void SetStatusBadge(const std::wstring& text, ULONGLONG duration_ms);

    // Во сколько раз указатель на лупе крупнее, чем получился бы при простом увеличении
    // картинки (1 — без изменений).
    void SetPointerScale(float scale);

    // Нужно ли перерисовать окно, даже если рабочий экран не менялся:
    // плашка появилась, сменилась или её время вышло, либо пора заменить устаревший указатель.
    bool NeedsRedraw() const;

    // Для журнала: откуда взят указатель, который сейчас рисуется, и каков он.
    PointerSource CurrentPointerSource() const { return pointer_texture_source_; }
    std::wstring PointerDescription() const;

    // Для проверок: рисует то же, что PresentFrame, но не показывает картинку на экране,
    // а копирует её в pixels (точки B, G, R, A; строки сверху вниз). Если задан
    // pointer_override, он рисуется вместо настоящего указателя системы.
    bool RenderToPixels(const CaptureFrame& frame, const ViewState& state, const CapturedPointer& pointer,
        const PointerLayers* pointer_override, std::vector<uint32_t>& pixels, SIZE& size);

    HWND hwnd() const { return hwnd_; }

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam);

    bool CreateSwapChain();
    bool CreatePipeline();
    void ResizeIfNeeded();
    bool Render(const CaptureFrame& frame, const ViewState& state, const CapturedPointer& pointer,
        const PointerLayers* pointer_override);
    bool PreparePointer(const CapturedPointer& captured);
    bool BuildPointerTextures(const PointerLayers& layers, bool flatten);
    bool CreatePixelTexture(const uint32_t* pixels, int width, int height,
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv);
    void DrawPointer(const ViewState& state);
    void ExpireOverlays();
    void DrawLayoutOverlay();
    void DrawStatusOverlay();
    void DrawTexturedQuad(ID3D11ShaderResourceView* srv, ID3D11BlendState* blend,
        float left_px, float top_px, float right_px, float bottom_px);
    int BadgeSide() const;
    bool CreateOverlayTexture(const std::wstring& text, const SIZE& target_size,
        Microsoft::WRL::ComPtr<ID3D11Texture2D>& texture,
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView>& srv);

    HWND hwnd_{};
    HMONITOR attached_monitor_{};
    ViewState view_state_{};

    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap_chain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_shader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_shader_;
    Microsoft::WRL::ComPtr<ID3D11InputLayout> input_layout_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> vertex_buffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> pointer_vertex_buffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> index_buffer_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> constant_buffer_;
    // Обычное наложение: цвет слоя уже умножен на его непрозрачность.
    Microsoft::WRL::ComPtr<ID3D11BlendState> blend_state_;
    // Наложение «переворотом»: белая точка слоя заменяет цвет экрана на противоположный.
    Microsoft::WRL::ComPtr<ID3D11BlendState> invert_blend_state_;

    // Устройство и контекст держим по счётчику ссылок: окно лупы может пережить объект
    // захвата, который их создал (захват пересоздаётся, а прежнее окно ещё не заменено).
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    SIZE window_size_{};

    // Указатель мыши: текстуры двух слоёв и то, из чего они сделаны.
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> pointer_color_srv_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> pointer_invert_srv_;
    SIZE pointer_size_{};
    POINT pointer_hotspot_{};
    PointerSource pointer_texture_source_{PointerSource::None};
    uint64_t pointer_texture_serial_{0};
    bool pointer_texture_flat_{false};
    float pointer_scale_{1.0f};
    // Форма от захвата экрана не совпала с указателем, установленным в системе: с какой формы
    // и с какого момента это замечено. Немного ждём новую форму, потом берём запасной путь.
    uint64_t pointer_stale_serial_{0};
    ULONGLONG pointer_stale_tick_{0};
    bool pointer_grace_active_{false};
    // Запасной путь: указатель, прочитанный через GDI.
    PointerLayers gdi_layers_;
    HCURSOR gdi_cursor_{};
    uint64_t gdi_serial_{0};
    bool gdi_valid_{false};
    ULONGLONG gdi_retry_tick_{0};

    Microsoft::WRL::ComPtr<ID3D11Texture2D> overlay_texture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> overlay_srv_;
    ULONGLONG overlay_expire_tick_{0};
    SIZE overlay_size_{400, 400};
    Microsoft::WRL::ComPtr<ID3D11Texture2D> status_overlay_texture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> status_overlay_srv_;
    SIZE status_overlay_size_{400, 400};
    ULONGLONG status_overlay_expire_tick_{0};
    bool overlay_dirty_{false};
};
