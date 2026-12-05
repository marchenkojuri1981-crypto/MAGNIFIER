#include "capture_engine.h"

#include "monitor_manager.h"
#include "logger.h"

#include <dxgi1_6.h>
#include <d3d11_1.h>
#include <string>
#include <utility>
#include <vector>

namespace {
constexpr UINT kFrameTimeoutMs = 16;
// Больше этого форма указателя не бывает: это картинка со стороной kPointerMaxSide.
constexpr UINT kMaxPointerShapeBytes = static_cast<UINT>(kPointerMaxSide) * static_cast<UINT>(kPointerMaxSide) * 4u;
}

CaptureEngine::CaptureEngine() = default;
CaptureEngine::~CaptureEngine() {
    Shutdown();
}

bool CaptureEngine::InitializeForMonitor(const MonitorInfo& source) {
    Shutdown();

    source_monitor_ = source;
    needs_reinitialize_ = false;

    if (!EnsureDevice()) {
        Logger::Error(L"Failed to initialize D3D11 device");
        return false;
    }

    if (!CreateDuplication(*source_monitor_)) {
        Logger::Error(L"Failed to create DXGI duplication");
        return false;
    }

    return true;
}

void CaptureEngine::Shutdown() {
    if (frame_acquired_ && duplication_) {
        duplication_->ReleaseFrame();
        frame_acquired_ = false;
    }
    duplication_.Reset();
    staging_.Reset();
    has_frame_ = false;
    current_frame_.Reset();
    context_.Reset();
    device_.Reset();
    source_monitor_.reset();
    needs_reinitialize_ = false;

    // Рабочий экран может смениться: прежняя форма указателя к новому не относится.
    // Счётчик номеров при этом не сбрасывается, чтобы номера никогда не повторялись.
    pointer_ = CapturedPointer{};
}

std::optional<CaptureFrame> CaptureEngine::AcquireFrame() {
    if (!duplication_) {
        return std::nullopt;
    }

    if (frame_acquired_) {
        duplication_->ReleaseFrame();
        frame_acquired_ = false;
        current_frame_.Reset();
    }

    DXGI_OUTDUPL_FRAME_INFO info{};
    Microsoft::WRL::ComPtr<IDXGIResource> resource;
    HRESULT hr = duplication_->AcquireNextFrame(kFrameTimeoutMs, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        return std::nullopt;
    }
    if (hr == DXGI_ERROR_ACCESS_LOST) {
        // Обычное дело: экран блокировки, запрос UAC, смена разрешения, полноэкранная игра.
        Logger::Info(L"Захват экрана прерван системой (DXGI_ERROR_ACCESS_LOST)");
        staging_.Reset();
        has_frame_ = false;
        frame_acquired_ = false;
        current_frame_.Reset();
        needs_reinitialize_ = true;
        duplication_.Reset();
        pointer_.drawn_by_system = false;
        return std::nullopt;
    }
    if (FAILED(hr)) {
        Logger::Failure(L"AcquireNextFrame: захват экрана остановился", hr);
        duplication_.Reset();
        staging_.Reset();
        has_frame_ = false;
        frame_acquired_ = false;
        current_frame_.Reset();
        needs_reinitialize_ = true;
        pointer_.drawn_by_system = false;
        return std::nullopt;
    }

    // Форму указателя можно забрать только сейчас, пока кадр не отпущен.
    UpdatePointer(info);

    // Windows отдаёт «кадр» и тогда, когда изменился только указатель мыши (сдвинулся или
    // сменил форму), а сама картинка осталась прежней. Копировать её заново в этом случае
    // незачем: на экранах 4K и 8K это десятки и сотни мегабайт на каждое движение мыши.
    const bool image_changed = !has_frame_ || info.AccumulatedFrames != 0 || info.LastPresentTime.QuadPart != 0;
    if (image_changed) {
        hr = resource.As(&current_frame_);
        if (FAILED(hr)) {
            duplication_->ReleaseFrame();
            Logger::Error(L"Failed to query frame texture");
            frame_acquired_ = false;
            current_frame_.Reset();
            return std::nullopt;
        }

        current_frame_->GetDesc(&frame_desc_);

        context_->CopyResource(staging_.Get(), current_frame_.Get());
        has_frame_ = true;
    }
    last_info_ = info;

    duplication_->ReleaseFrame();
    frame_acquired_ = false;
    current_frame_.Reset();

    CaptureFrame frame{};
    frame.texture = staging_.Get();
    frame.info = info;
    return frame;
}

CaptureFrame CaptureEngine::LastFrame() const {
    CaptureFrame frame{};
    frame.texture = staging_.Get();
    frame.info = last_info_;
    return frame;
}

void CaptureEngine::ReleaseFrame() {
    if (frame_acquired_ && duplication_) {
        duplication_->ReleaseFrame();
        frame_acquired_ = false;
        current_frame_.Reset();
    }
}

bool CaptureEngine::Reinitialize() {
    if (!source_monitor_) {
        return false;
    }

    if (!EnsureDevice()) {
        return false;
    }

    duplication_.Reset();
    staging_.Reset();
    has_frame_ = false;
    frame_acquired_ = false;
    current_frame_.Reset();
    // Последнюю известную форму указателя оставляем: новый захват может её не повторить.
    // А вот кто рисует указатель, после перерыва неизвестно, пока Windows не сообщит заново.
    pointer_.drawn_by_system = false;

    if (!CreateDuplication(*source_monitor_)) {
        needs_reinitialize_ = true;
        return false;
    }

    needs_reinitialize_ = false;
    return true;
}

void CaptureEngine::UpdatePointer(const DXGI_OUTDUPL_FRAME_INFO& info) {
    // Ненулевое время означает, что с прошлого кадра Windows что-то сообщила об указателе.
    if (info.LastMouseUpdateTime.QuadPart != 0) {
        pointer_.drawn_by_system = info.PointerPosition.Visible != FALSE;
    }

    // Форма приходит только тогда, когда она изменилась.
    if (info.PointerShapeBufferSize == 0) {
        return;
    }
    if (info.PointerShapeBufferSize > kMaxPointerShapeBytes) {
        Logger::Error(L"Форма указателя от Windows слишком велика: " +
            std::to_wstring(info.PointerShapeBufferSize) + L" байт");
        return;
    }

    pointer_shape_buffer_.resize(info.PointerShapeBufferSize);
    UINT required = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO shape{};
    const HRESULT hr = duplication_->GetFramePointerShape(info.PointerShapeBufferSize,
        pointer_shape_buffer_.data(), &required, &shape);
    if (FAILED(hr)) {
        Logger::Failure(L"GetFramePointerShape: не удалось получить форму указателя", hr);
        return;
    }

    PointerLayers layers;
    if (!PointerLayersFromShape(static_cast<int>(shape.Type), static_cast<int>(shape.Width),
            static_cast<int>(shape.Height), static_cast<int>(shape.Pitch),
            pointer_shape_buffer_.data(), pointer_shape_buffer_.size(),
            static_cast<int>(shape.HotSpot.x), static_cast<int>(shape.HotSpot.y), layers)) {
        Logger::Error(L"Форма указателя от Windows не разобрана (вид " + std::to_wstring(shape.Type) + L", " +
            std::to_wstring(shape.Width) + L"x" + std::to_wstring(shape.Height) + L")");
        return;
    }

    pointer_.layers = std::move(layers);
    pointer_.serial = ++pointer_serial_counter_;
    pointer_.shape_type = static_cast<int>(shape.Type);

    // Запоминаем, какому указателю принадлежит форма. Если позже в системе окажется другой
    // указатель, а новой формы так и не придёт, окно лупы поймёт, что эта форма устарела.
    CURSORINFO cursor_info{};
    cursor_info.cbSize = sizeof(cursor_info);
    pointer_.cursor = GetCursorInfo(&cursor_info) ? cursor_info.hCursor : nullptr;
}

bool CaptureEngine::EnsureDevice() {
    if (device_) {
        return true;
    }

    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
#if defined(_DEBUG)
    flags |= D3D11_CREATE_DEVICE_DEBUG;
#endif

    std::vector<D3D_FEATURE_LEVEL> levels = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    D3D_FEATURE_LEVEL created{};
    HRESULT hr = D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        flags,
        levels.data(),
        static_cast<UINT>(levels.size()),
        D3D11_SDK_VERSION,
        &device_,
        &created,
        &context_);

    if (FAILED(hr)) {
        Logger::Failure(L"D3D11CreateDevice: не удалось создать устройство Direct3D", hr);
        return false;
    }

    return true;
}

bool CaptureEngine::CreateDuplication(const MonitorInfo& source) {
    Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
    HRESULT hr = device_.As(&dxgi_device);
    if (FAILED(hr)) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device->GetAdapter(&adapter);
    if (FAILED(hr)) {
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIOutput> matched_output;
    UINT index = 0;
    while (true) {
        Microsoft::WRL::ComPtr<IDXGIOutput> output;
        // Список кончился (DXGI_ERROR_NOT_FOUND) либо видеокарта сейчас не отвечает
        // (перезапуск драйвера, отключение монитора): в обоих случаях выхода больше нет.
        if (FAILED(adapter->EnumOutputs(index++, &output)) || !output) {
            break;
        }

        DXGI_OUTPUT_DESC desc{};
        if (FAILED(output->GetDesc(&desc))) {
            continue;
        }

        if (desc.Monitor == source.handle) {
            matched_output = output;
            output_desc_ = desc;
            break;
        }
    }

    if (!matched_output) {
        Logger::Error(L"Рабочий экран не найден среди выходов видеокарты, к которой привязано устройство Direct3D");
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
    hr = matched_output.As(&output1);
    if (FAILED(hr)) {
        return false;
    }

    hr = output1->DuplicateOutput(device_.Get(), &duplication_);
    if (FAILED(hr)) {
        Logger::Failure(L"DuplicateOutput: не удалось начать захват рабочего экрана", hr);
        return false;
    }

    DXGI_OUTDUPL_DESC duplic_desc{};
    duplication_->GetDesc(&duplic_desc);

    frame_desc_.Width = duplic_desc.ModeDesc.Width;
    frame_desc_.Height = duplic_desc.ModeDesc.Height;
    frame_desc_.Format = duplic_desc.ModeDesc.Format;
    frame_desc_.ArraySize = 1;
    frame_desc_.MipLevels = 1;
    frame_desc_.SampleDesc.Count = 1;
    frame_desc_.SampleDesc.Quality = 0;
    frame_desc_.Usage = D3D11_USAGE_DEFAULT;
    frame_desc_.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    frame_desc_.CPUAccessFlags = 0;
    frame_desc_.MiscFlags = 0;

    staging_.Reset();
    has_frame_ = false;
    hr = device_->CreateTexture2D(&frame_desc_, nullptr, &staging_);
    if (FAILED(hr)) {
        Logger::Failure(L"CreateTexture2D: не удалось создать текстуру для кадра", hr);
        return false;
    }

    return true;
}
