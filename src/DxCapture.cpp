// src/DxCapture.cpp
#include "DxCapture.h"
#include <Logger.h>
#include <limits>

namespace {
void LogHResult(const wchar_t* operation, HRESULT result) {
    CLogger::LogError(operation, static_cast<DWORD>(result));
    CLogger::Message(0, L"%s HRESULT=0x%08X", operation,
        static_cast<unsigned int>(result));
}
}

bool GetAttachedMonitorIndices(std::vector<int>& monitorIndices) {
    monitorIndices.clear();
    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        LogHResult(L"CreateDXGIFactory1 failed while enumerating displays", hr);
        return false;
    }

    int outputIndex = 0;
    for (UINT adapterIndex = 0; ; ++adapterIndex) {
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        hr = factory->EnumAdapters(adapterIndex, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) {
            LogHResult(L"IDXGIFactory::EnumAdapters failed while enumerating displays", hr);
            return false;
        }

        for (UINT adapterOutputIndex = 0; ; ++adapterOutputIndex) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(adapterOutputIndex, &output);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(hr)) {
                LogHResult(L"IDXGIAdapter::EnumOutputs failed while enumerating displays", hr);
                return false;
            }
            if (outputIndex == (std::numeric_limits<int>::max)()) {
                CLogger::LogMessage(L"Too many DXGI outputs to enumerate display indices");
                return false;
            }

            DXGI_OUTPUT_DESC desc{};
            hr = output->GetDesc(&desc);
            if (FAILED(hr)) {
                LogHResult(L"IDXGIOutput::GetDesc failed while enumerating displays", hr);
                return false;
            }
            if (desc.AttachedToDesktop) monitorIndices.push_back(outputIndex);
            ++outputIndex;
        }
    }
    return true;
}

DxCapture::DxCapture(int monitorIndex, int fps)
    : monitorIndex_(monitorIndex), fps_(fps) {
}

DxCapture::~DxCapture() {
    Stop();
}

bool DxCapture::Start() {
    if (device_ || context_ || duplication_)
        Stop();

    Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
        LogHResult(L"CreateDXGIFactory1 failed", hr);
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> selectedAdapter;
    Microsoft::WRL::ComPtr<IDXGIOutput> output;
    int outputIndex = 0;
    for (UINT adapterIndex = 0; !output; ++adapterIndex) {
        Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
        hr = factory->EnumAdapters(adapterIndex, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) {
            LogHResult(L"IDXGIFactory::EnumAdapters failed", hr);
            return false;
        }

        for (UINT adapterOutputIndex = 0; ; ++adapterOutputIndex) {
            Microsoft::WRL::ComPtr<IDXGIOutput> candidate;
            hr = adapter->EnumOutputs(adapterOutputIndex, &candidate);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(hr)) {
                LogHResult(L"IDXGIAdapter::EnumOutputs failed", hr);
                return false;
            }
            if (outputIndex++ == monitorIndex_) {
                output = candidate;
                selectedAdapter = adapter;
                break;
            }
        }
    }
    if (!output) {
        CLogger::Message(0, L"No DXGI output found for monitor index %d", monitorIndex_);
        return false;
    }

    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
    D3D_FEATURE_LEVEL usedLevel;
    hr = D3D11CreateDevice(
        selectedAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        levels, _countof(levels), D3D11_SDK_VERSION,
        &device_, &usedLevel, &context_);

    if (FAILED(hr)) {
        LogHResult(L"D3D11CreateDevice failed", hr);
        return false;
    }
    CLogger::Message(0, L"Created D3D11 device; feature level=0x%04X",
        static_cast<unsigned int>(usedLevel));

    Microsoft::WRL::ComPtr<IDXGIOutput1> output1;
    hr = output.As(&output1);
    if (FAILED(hr)) {
        LogHResult(L"Query IDXGIOutput1 failed", hr);
        return false;
    }

    DXGI_OUTPUT_DESC desc{};
    hr = output->GetDesc(&desc);
    if (FAILED(hr)) {
        LogHResult(L"IDXGIOutput::GetDesc failed", hr);
        return false;
    }
    width_ = desc.DesktopCoordinates.right - desc.DesktopCoordinates.left;
    height_ = desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top;
    CLogger::Message(0, L"Selected output '%s': %dx%d, attached=%s",
        desc.DeviceName, width_, height_, desc.AttachedToDesktop ? L"yes" : L"no");

    hr = output1->DuplicateOutput(device_.Get(), &duplication_);
    if (FAILED(hr)) {
        LogHResult(L"IDXGIOutput1::DuplicateOutput failed", hr);
        return false;
    }

    CLogger::Message(0, L"Desktop duplication started: %dx%d", width_, height_);
    return true;
}

void DxCapture::Stop() {
    duplication_.Reset();
    lastTexture_.Reset();
    context_.Reset();
    device_.Reset();
}

bool DxCapture::Recover(HRESULT reason) {
    const ULONGLONG now = GetTickCount64();
    if (now - lastRecoveryAttempt_ < 5000)
        return false;

    lastRecoveryAttempt_ = now;
    LogHResult(L"Desktop duplication lost; recreating capture device", reason);
    Stop();
    if (!Start()) {
        CLogger::LogMessage(L"Desktop capture recovery failed; will retry shortly");
        return false;
    }

    CLogger::LogMessage(L"Desktop capture recovered successfully");
    return true;
}

ID3D11Texture2D* DxCapture::Capture() {
    if (!duplication_) {
        Recover(DXGI_ERROR_ACCESS_LOST);
        return nullptr;
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
    Microsoft::WRL::ComPtr<IDXGIResource> resource;

    HRESULT hr = duplication_->AcquireNextFrame(0, &frameInfo, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return lastTexture_.Get();
    if (hr == DXGI_ERROR_ACCESS_LOST || hr == DXGI_ERROR_DEVICE_REMOVED ||
        hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_INVALID_CALL) {
        Recover(hr);
        return nullptr;
    }
    if (FAILED(hr)) {
        static ULONGLONG lastLoggedAt = 0;
        const ULONGLONG now = GetTickCount64();
        if (lastLoggedAt == 0 || now - lastLoggedAt >= 5000) {
            lastLoggedAt = now;
            LogHResult(L"IDXGIOutputDuplication::AcquireNextFrame failed", hr);
        }
        return nullptr;
    }

    const auto releaseFrame = [this]() {
        const HRESULT releaseResult = duplication_->ReleaseFrame();
        if (FAILED(releaseResult)) {
            LogHResult(L"IDXGIOutputDuplication::ReleaseFrame failed", releaseResult);
            Recover(releaseResult);
            return false;
        }
        return true;
    };

    // 获取纹理
    Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
    hr = resource.As(&texture);
    if (FAILED(hr)) {
        LogHResult(L"Query captured ID3D11Texture2D failed", hr);
        releaseFrame();
        return nullptr;
    }

    // Keep a reusable GPU texture so hardware encoders can consume it directly.
    D3D11_TEXTURE2D_DESC textureDesc{};
    texture->GetDesc(&textureDesc);
    D3D11_TEXTURE2D_DESC currentDesc{};
    if (lastTexture_) lastTexture_->GetDesc(&currentDesc);
    if (!lastTexture_ || currentDesc.Width != textureDesc.Width ||
        currentDesc.Height != textureDesc.Height || currentDesc.Format != textureDesc.Format) {
        lastTexture_.Reset();
        textureDesc.Usage = D3D11_USAGE_DEFAULT;
        textureDesc.BindFlags = D3D11_BIND_RENDER_TARGET;
        textureDesc.CPUAccessFlags = 0;
        textureDesc.MiscFlags = 0;
        hr = device_->CreateTexture2D(&textureDesc, nullptr, &lastTexture_);
        if (FAILED(hr)) {
            LogHResult(L"ID3D11Device::CreateTexture2D capture texture failed", hr);
            releaseFrame();
            return nullptr;
        }
    }

    context_->CopyResource(lastTexture_.Get(), texture.Get());
    if (!releaseFrame()) return nullptr;
    return lastTexture_.Get();
}

// ============ 工厂函数实现 ============
ICapture* CreateCapture(int monitorIndex, int fps) {
    return new DxCapture(monitorIndex, fps);
}