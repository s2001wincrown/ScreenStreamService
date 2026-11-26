// NvencEncoder.cpp
#include "NvencEncoder.h"
#include <cstring>
#include <wrl/client.h>
#include <Logger.h>
using Microsoft::WRL::ComPtr;

struct NvencEncoder::Impl {
    NV_ENCODE_API_FUNCTION_LIST fn = { NV_ENCODE_API_FUNCTION_LIST_VER };
    HMODULE apiModule = nullptr;
    void* encoder = nullptr;
    NV_ENC_REGISTERED_PTR registeredResource = nullptr;
    NV_ENC_OUTPUT_PTR outputBuffer = nullptr;
    int width = 0;
    int height = 0;
    ID3D11Device* device = nullptr;
    ComPtr<ID3D11Texture2D> registeredTexture;
};

NvencEncoder::NvencEncoder() : pimpl_(std::make_unique<Impl>()) {}
NvencEncoder::~NvencEncoder() { Close(); }

bool NvencEncoder::Open(int, int, int, int, int) {
    CLogger::LogMessage(L"NVENC requires the active capture D3D11 device");
    return false;
}

bool NvencEncoder::OpenWithDevice(int w, int h, int fps, int bitrateBps, int gopSize,
                                  ID3D11Device* device) {
    Close();
    if (!device || w <= 0 || h <= 0 || fps <= 0 || bitrateBps <= 0 || gopSize <= 0) {
        CLogger::LogMessage(L"NVENC: invalid device or encoder settings");
        return false;
    }

    auto* p = pimpl_.get();
    p->width = w;
    p->height = h;
    p->device = device;
    p->apiModule = LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!p->apiModule) {
        CLogger::LogError(L"NVENC: loading nvEncodeAPI64.dll failed", GetLastError());
        Close();
        return false;
    }
    using CreateInstanceFunction = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
    auto createInstance = reinterpret_cast<CreateInstanceFunction>(
        GetProcAddress(p->apiModule, "NvEncodeAPICreateInstance"));
    if (!createInstance) {
        CLogger::LogError(L"NVENC: NvEncodeAPICreateInstance export not found", GetLastError());
        Close();
        return false;
    }
    NVENCSTATUS status = createInstance(&p->fn);
    if (status != NV_ENC_SUCCESS) {
        CLogger::Message(0, L"NVENC: API initialization failed with status %d", status);
        Close();
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session{};
    session.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    session.device = device;
    session.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    session.apiVersion = NVENCAPI_VERSION;
    status = p->fn.nvEncOpenEncodeSessionEx(&session, &p->encoder);
    if (status != NV_ENC_SUCCESS) {
        CLogger::Message(0, L"NVENC: opening D3D11 session failed with status %d", status);
        Close();
        return false;
    }

    NV_ENC_PRESET_CONFIG presetCfg{};
    presetCfg.version = NV_ENC_PRESET_CONFIG_VER;
    presetCfg.presetCfg.version = NV_ENC_CONFIG_VER;
    status = p->fn.nvEncGetEncodePresetConfigEx(p->encoder, NV_ENC_CODEC_H264_GUID,
        NV_ENC_PRESET_P1_GUID, NV_ENC_TUNING_INFO_LOW_LATENCY, &presetCfg);
    if (status != NV_ENC_SUCCESS) {
        CLogger::Message(0, L"NVENC: querying low-latency preset failed with status %d", status);
        Close();
        return false;
    }

    NV_ENC_CONFIG* config = &presetCfg.presetCfg;
    config->rcParams.rateControlMode = NV_ENC_PARAMS_RC_CBR;
    config->rcParams.averageBitRate = static_cast<uint32_t>(bitrateBps);
    config->rcParams.maxBitRate = static_cast<uint32_t>(bitrateBps);
    config->gopLength = static_cast<uint32_t>(gopSize);
    config->frameIntervalP = 1;
    config->encodeCodecConfig.h264Config.idrPeriod = static_cast<uint32_t>(gopSize);
    config->encodeCodecConfig.h264Config.repeatSPSPPS = 1;

    NV_ENC_INITIALIZE_PARAMS initParams{};
    initParams.version = NV_ENC_INITIALIZE_PARAMS_VER;
    initParams.encodeGUID = NV_ENC_CODEC_H264_GUID;
    initParams.presetGUID = NV_ENC_PRESET_P1_GUID;
    initParams.encodeWidth = static_cast<uint32_t>(w);
    initParams.encodeHeight = static_cast<uint32_t>(h);
    initParams.darWidth = static_cast<uint32_t>(w);
    initParams.darHeight = static_cast<uint32_t>(h);
    initParams.frameRateNum = static_cast<uint32_t>(fps);
    initParams.frameRateDen = 1;
    initParams.enablePTD = 1;
    initParams.tuningInfo = NV_ENC_TUNING_INFO_LOW_LATENCY;
    initParams.encodeConfig = config;
    status = p->fn.nvEncInitializeEncoder(p->encoder, &initParams);
    if (status != NV_ENC_SUCCESS) {
        CLogger::Message(0, L"NVENC: encoder initialization failed with status %d", status);
        Close();
        return false;
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER output{};
    output.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    status = p->fn.nvEncCreateBitstreamBuffer(p->encoder, &output);
    if (status != NV_ENC_SUCCESS) {
        CLogger::Message(0, L"NVENC: bitstream buffer creation failed with status %d", status);
        Close();
        return false;
    }
    p->outputBuffer = output.bitstreamBuffer;
    return true;
}

EncodedFrame NvencEncoder::Encode(ID3D11Texture2D* texture) {
    EncodedFrame frame;
    auto* p = pimpl_.get();
    if (!p->encoder || !texture) return frame;

    ComPtr<ID3D11Device> textureDevice;
    texture->GetDevice(&textureDevice);
    if (textureDevice.Get() != p->device) {
        CLogger::LogMessage(L"NVENC: input texture belongs to a different D3D11 device");
        return frame;
    }

    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format != DXGI_FORMAT_B8G8R8A8_UNORM ||
        desc.Width < static_cast<UINT>(p->width) ||
        desc.Height < static_cast<UINT>(p->height)) {
        CLogger::Message(0, L"NVENC: unsupported input texture format/dimensions %u, %ux%u",
            static_cast<unsigned int>(desc.Format), desc.Width, desc.Height);
        return frame;
    }

    if (p->registeredTexture.Get() != texture) {
        if (p->registeredResource) {
            p->fn.nvEncUnregisterResource(p->encoder, p->registeredResource);
            p->registeredResource = nullptr;
            p->registeredTexture.Reset();
        }
        NV_ENC_REGISTER_RESOURCE resource{};
        resource.version = NV_ENC_REGISTER_RESOURCE_VER;
        resource.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
        resource.width = desc.Width;
        resource.height = desc.Height;
        resource.subResourceIndex = 0;
        resource.resourceToRegister = texture;
        resource.bufferFormat = NV_ENC_BUFFER_FORMAT_ARGB;
        resource.bufferUsage = NV_ENC_INPUT_IMAGE;
        const NVENCSTATUS registerStatus = p->fn.nvEncRegisterResource(p->encoder, &resource);
        if (registerStatus != NV_ENC_SUCCESS) {
            CLogger::Message(0, L"NVENC: registering D3D11 texture failed with status %d",
                registerStatus);
            return frame;
        }
        p->registeredResource = resource.registeredResource;
        p->registeredTexture = texture;
    }

    NV_ENC_MAP_INPUT_RESOURCE mapped{};
    mapped.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mapped.registeredResource = p->registeredResource;
    NVENCSTATUS status = p->fn.nvEncMapInputResource(p->encoder, &mapped);
    if (status != NV_ENC_SUCCESS) {
        CLogger::Message(0, L"NVENC: mapping D3D11 texture failed with status %d", status);
        return frame;
    }

    NV_ENC_PIC_PARAMS picture{};
    picture.version = NV_ENC_PIC_PARAMS_VER;
    picture.inputBuffer = mapped.mappedResource;
    picture.bufferFmt = mapped.mappedBufferFmt;
    picture.inputWidth = desc.Width;
    picture.inputHeight = desc.Height;
    picture.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    picture.outputBitstream = p->outputBuffer;
    picture.inputTimeStamp = static_cast<uint64_t>(frameCount_);
    picture.frameIdx = static_cast<uint32_t>(frameCount_);
    status = p->fn.nvEncEncodePicture(p->encoder, &picture);
    const NVENCSTATUS unmapStatus = p->fn.nvEncUnmapInputResource(
        p->encoder, mapped.mappedResource);
    if (status != NV_ENC_SUCCESS) {
        if (status != NV_ENC_ERR_NEED_MORE_INPUT)
            CLogger::Message(0, L"NVENC: encoding frame failed with status %d", status);
        return frame;
    }
    if (unmapStatus != NV_ENC_SUCCESS) {
        CLogger::Message(0, L"NVENC: unmapping input texture failed with status %d", unmapStatus);
        return frame;
    }

    NV_ENC_LOCK_BITSTREAM bitstream{};
    bitstream.version = NV_ENC_LOCK_BITSTREAM_VER;
    bitstream.outputBitstream = p->outputBuffer;
    status = p->fn.nvEncLockBitstream(p->encoder, &bitstream);
    if (status != NV_ENC_SUCCESS) {
        CLogger::Message(0, L"NVENC: locking output bitstream failed with status %d", status);
        return frame;
    }

    frame.annexb.assign(static_cast<uint8_t*>(bitstream.bitstreamBufferPtr),
        static_cast<uint8_t*>(bitstream.bitstreamBufferPtr) + bitstream.bitstreamSizeInBytes);
    frame.keyframe = bitstream.pictureType == NV_ENC_PIC_TYPE_IDR;
    frame.pts = static_cast<int64_t>(bitstream.outputTimeStamp);
    const NVENCSTATUS unlockStatus = p->fn.nvEncUnlockBitstream(p->encoder, p->outputBuffer);
    if (unlockStatus != NV_ENC_SUCCESS) {
        CLogger::Message(0, L"NVENC: unlocking output bitstream failed with status %d", unlockStatus);
        frame.annexb.clear();
        return frame;
    }
    ++frameCount_;
    return frame;
}

void NvencEncoder::Close() {
    auto* p = pimpl_.get();
    if (p->encoder) {
        if (p->registeredResource) {
            p->fn.nvEncUnregisterResource(p->encoder, p->registeredResource);
            p->registeredResource = nullptr;
        }
        p->registeredTexture.Reset();

        NV_ENC_PIC_PARAMS flush{};
        flush.version = NV_ENC_PIC_PARAMS_VER;
        flush.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
        p->fn.nvEncEncodePicture(p->encoder, &flush);
        if (p->outputBuffer) {
            p->fn.nvEncDestroyBitstreamBuffer(p->encoder, p->outputBuffer);
            p->outputBuffer = nullptr;
        }
        p->fn.nvEncDestroyEncoder(p->encoder);
        p->encoder = nullptr;
    }
    p->device = nullptr;
    p->width = 0;
    p->height = 0;
    if (p->apiModule) {
        FreeLibrary(p->apiModule);
        p->apiModule = nullptr;
    }
    frameCount_ = 0;
}