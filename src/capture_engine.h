#pragma once

#include "monitor_manager.h"
#include "pointer_layers.h"

#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdint>
#include <optional>
#include <vector>

struct CaptureFrame {
    ID3D11Texture2D* texture{};
    DXGI_OUTDUPL_FRAME_INFO info{};
};

// Указатель мыши, каким его показывает Windows на рабочем экране. На захваченной картинке
// указателя обычно нет: Windows рисует его отдельно и отдельно же сообщает его форму.
struct CapturedPointer {
    // Изображение указателя. Пусто, пока Windows ни разу его не передала.
    PointerLayers layers;
    // Номер изображения: растёт с каждым новым. 0 — изображения ещё нет.
    uint64_t serial{0};
    // Вид формы, как его назвала Windows (kPointerShapeMonochrome, ...Color, ...MaskedColor).
    int shape_type{0};
    // Какой указатель был установлен в системе в тот момент, когда пришло это изображение.
    HCURSOR cursor{};
    // true — Windows сейчас рисует указатель на рабочем экране отдельно от картинки, и на
    // захваченных кадрах его нет. false — это неизвестно, либо указатель уже есть на самой
    // картинке (так бывает, например, при включённом «следе указателя»), либо он на другом экране.
    bool drawn_by_system{false};
};

class CaptureEngine {
public:
    CaptureEngine();
    ~CaptureEngine();

    bool InitializeForMonitor(const MonitorInfo& source);
    void Shutdown();

    // Новый кадр рабочего экрана, если он есть. Пока на экране ничего не меняется, кадров нет.
    std::optional<CaptureFrame> AcquireFrame();
    void ReleaseFrame();

    // Последний полученный кадр. Нужен, чтобы перерисовать лупу, когда изменился только масштаб,
    // положение вида или плашка, а сам рабочий экран остался прежним.
    bool HasFrame() const { return has_frame_ && staging_; }
    CaptureFrame LastFrame() const;

    bool NeedsReinitialize() const { return needs_reinitialize_; }
    bool Reinitialize();

    ID3D11Device* Device() const { return device_.Get(); }
    ID3D11DeviceContext* Context() const { return context_.Get(); }
    const DXGI_OUTPUT_DESC& OutputDesc() const { return output_desc_; }
    const D3D11_TEXTURE2D_DESC& FrameDesc() const { return frame_desc_; }

    // Форма указателя, которую Windows передала вместе с кадрами.
    const CapturedPointer& Pointer() const { return pointer_; }

private:
    bool EnsureDevice();
    bool CreateDuplication(const MonitorInfo& source);
    // Забирает сведения об указателе из только что полученного кадра (пока кадр не отпущен).
    void UpdatePointer(const DXGI_OUTDUPL_FRAME_INFO& info);

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> duplication_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> current_frame_;
    bool frame_acquired_{false};
    bool has_frame_{false};
    DXGI_OUTDUPL_FRAME_INFO last_info_{};
    DXGI_OUTPUT_DESC output_desc_{};
    D3D11_TEXTURE2D_DESC frame_desc_{};
    std::optional<MonitorInfo> source_monitor_;
    bool needs_reinitialize_{false};

    CapturedPointer pointer_;
    uint64_t pointer_serial_counter_{0};
    std::vector<uint8_t> pointer_shape_buffer_;
};
