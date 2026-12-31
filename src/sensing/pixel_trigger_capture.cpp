// GDI DIBSection and DXGI Desktop Duplication capture back-ends of PixelTriggerEngine.
// Split from pixel_trigger_engine.cpp: device/duplication lifetime and the per-pixel
// format-conversion copy loops live here, next to each other, in one translation unit.

#include "pixel_trigger_internal.hpp"

namespace mask::triggers::pixel_internal {

// ---- GdiRoiCapture -------------------------------------------------------------------

bool GdiRoiCapture::EnsureInitialized() noexcept {
    if (memDc_ != nullptr && dib_ != nullptr && bits_ != nullptr) {
        return true;
    }
    Shutdown();

    const HDC screenDc = GetDC(nullptr);
    if (screenDc == nullptr) {
        return false;
    }

    memDc_ = CreateCompatibleDC(screenDc);
    ReleaseDC(nullptr, screenDc);
    if (memDc_ == nullptr) {
        return false;
    }

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = kPatchSize;
    bmi.bmiHeader.biHeight      = -kPatchSize; // Top-down DIB
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* rawBits = nullptr;
    dib_ = CreateDIBSection(memDc_, &bmi, DIB_RGB_COLORS, &rawBits, nullptr, 0);
    if (dib_ == nullptr || rawBits == nullptr) {
        Shutdown();
        return false;
    }

    oldBmp_ = SelectObject(memDc_, dib_);
    bits_   = static_cast<uint32_t*>(rawBits);
    return true;
}

void GdiRoiCapture::Shutdown() noexcept {
    if (memDc_ != nullptr) {
        if (oldBmp_ != nullptr) {
            SelectObject(memDc_, oldBmp_);
            oldBmp_ = nullptr;
        }
        if (dib_ != nullptr) {
            DeleteObject(dib_);
            dib_ = nullptr;
        }
        DeleteDC(memDc_);
        memDc_ = nullptr;
    } else if (dib_ != nullptr) {
        DeleteObject(dib_);
        dib_ = nullptr;
    }
    bits_ = nullptr;
}

bool GdiRoiCapture::CaptureRect(
    int32_t screenLeft,
    int32_t screenTop,
    int32_t width,
    int32_t height,
    uint32_t outPatch[kPatchSize * kPatchSize]
) noexcept {
    if (width <= 0 || height <= 0 || width > kPatchSize || height > kPatchSize) {
        return false;
    }
    if (!EnsureInitialized()) {
        return false;
    }

    const HDC screenDc = GetDC(nullptr);
    if (screenDc == nullptr) {
        return false;
    }

    const BOOL ok = BitBlt(memDc_, 0, 0, width, height, screenDc, screenLeft, screenTop, SRCCOPY);
    const BOOL flushed = GdiFlush();
    ReleaseDC(nullptr, screenDc);
    if (ok == FALSE || !flushed) {
        return false;
    }

    for (int32_t y = 0; y < height; ++y) {
        const uint32_t* srcRow = bits_ + static_cast<size_t>(y * kPatchSize);
        uint32_t*       dstRow = outPatch + static_cast<size_t>(y * kPatchSize);
        for (int32_t x = 0; x < width; ++x) {
            dstRow[x] = srcRow[x] & 0x00FFFFFFU; // BGRA little-endian -> 0x00RRGGBB
        }
    }
    return true;
}

// ---- DxgiDesktopCapture --------------------------------------------------------------

DxgiDesktopCapture::DxgiDesktopCapture() noexcept {
    dirtyRects_.reserve(64U);
    moveRects_.reserve(64U);
}

void DxgiDesktopCapture::Shutdown() noexcept {
    for (auto& out : outputs_) {
        if (out.frameAcquired && out.dup != nullptr) {
            out.dup->ReleaseFrame();
        }
        SafeRelease(out.acquiredTex);
        SafeRelease(out.dup);
        out = OutputSlot{};
    }
    outputCount_ = 0;
    dirtyRects_.clear();
    moveRects_.clear();
    dirtyRectCount_    = 0U;
    moveRectCount_     = 0U;
    dirtyRectsSlotIdx_ = kMaxMonitors;
    SafeRelease(readbackFence_);
    SafeRelease(atomicStagingTex_);
    SafeRelease(stagingTex_);
    stagingFormat_ = DXGI_FORMAT_B8G8R8A8_UNORM;
    SafeRelease(context_);
    SafeRelease(device_);
    initialized_ = false;
}

bool DxgiDesktopCapture::EnsureInitialized(uint64_t nowUs, const MonitorInfoEntry& mon) noexcept {
    if (IsReady()) {
        return true;
    }
    if (nowUs < retryAfterUs_) {
        return false;
    }

    Shutdown();
    if (dirtyRects_.capacity() < 64U) {
        dirtyRects_.reserve(64U);
    }
    if (moveRects_.capacity() < 64U) {
        moveRects_.reserve(64U);
    }

    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) ||
        factory == nullptr) {
        retryAfterUs_ = nowUs + kRetryBackoffUs;
        return false;
    }

    IDXGIAdapter1* chosenAdapter   = nullptr;
    IDXGIAdapter1* fallbackAdapter = nullptr;
    for (UINT ai = 0; ; ++ai) {
        IDXGIAdapter1* adapter = nullptr;
        if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        if (adapter == nullptr) {
            continue;
        }

        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0U) {
            adapter->Release();
            continue;
        }

        bool hasTarget   = false;
        bool hasAnyOutput = false;
        for (UINT oi = 0; ; ++oi) {
            IDXGIOutput* output = nullptr;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (output != nullptr) {
                DXGI_OUTPUT_DESC od{};
                if (SUCCEEDED(output->GetDesc(&od)) && od.AttachedToDesktop != FALSE) {
                    hasAnyOutput = true;
                    if (od.DesktopCoordinates.left == mon.left && od.DesktopCoordinates.top == mon.top) {
                        hasTarget = true;
                    }
                }
                output->Release();
            }
        }

        if (hasTarget) {
            chosenAdapter = adapter;
            break;
        }
        if (hasAnyOutput && fallbackAdapter == nullptr) {
            fallbackAdapter = adapter;
        } else {
            adapter->Release();
        }
    }

    if (chosenAdapter == nullptr) {
        chosenAdapter   = fallbackAdapter;
        fallbackAdapter = nullptr;
    } else {
        SafeRelease(fallbackAdapter);
    }

    const D3D_FEATURE_LEVEL featureLevels[3] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1
    };
    D3D_FEATURE_LEVEL actualLevel = D3D_FEATURE_LEVEL_11_0;
    const UINT createFlags        = D3D11_CREATE_DEVICE_SINGLETHREADED;

    HRESULT hr = E_FAIL;
    if (chosenAdapter != nullptr) {
        hr = D3D11CreateDevice(
            chosenAdapter,
            D3D_DRIVER_TYPE_UNKNOWN,
            nullptr,
            createFlags,
            featureLevels,
            static_cast<UINT>(std::size(featureLevels)),
            D3D11_SDK_VERSION,
            &device_,
            &actualLevel,
            &context_
        );
    } else {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            createFlags,
            featureLevels,
            static_cast<UINT>(std::size(featureLevels)),
            D3D11_SDK_VERSION,
            &device_,
            &actualLevel,
            &context_
        );
    }

    SafeRelease(factory);

    if (FAILED(hr) || device_ == nullptr || context_ == nullptr) {
        SafeRelease(chosenAdapter);
        Shutdown();
        retryAfterUs_ = nowUs + kRetryBackoffUs;
        return false;
    }

    {
        IDXGIDevice1* dxgiDev1 = nullptr;
        if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&dxgiDev1))) &&
            dxgiDev1 != nullptr) {
            dxgiDev1->SetMaximumFrameLatency(1U);
            dxgiDev1->Release();
        }
    }

    if (!EnsureStagingTextureFormat(DXGI_FORMAT_B8G8R8A8_UNORM)) {
        SafeRelease(chosenAdapter);
        Shutdown();
        retryAfterUs_ = nowUs + kRetryBackoffUs;
        return false;
    }

    {
        D3D11_QUERY_DESC qDesc{};
        qDesc.Query     = D3D11_QUERY_EVENT;
        qDesc.MiscFlags = 0U;
        if (FAILED(device_->CreateQuery(&qDesc, &readbackFence_)) || readbackFence_ == nullptr) {
            SafeRelease(readbackFence_);
        }
    }

    IDXGIAdapter* activeAdapter = nullptr;
    if (chosenAdapter != nullptr) {
        activeAdapter = chosenAdapter;
    } else {
        IDXGIDevice* dxgiDevice = nullptr;
        if (SUCCEEDED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) &&
            dxgiDevice != nullptr) {
            dxgiDevice->GetAdapter(&activeAdapter);
            dxgiDevice->Release();
        }
    }

    if (activeAdapter != nullptr) {
        for (UINT oi = 0; outputCount_ < kMaxMonitors; ++oi) {
            IDXGIOutput* output = nullptr;
            if (activeAdapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (output == nullptr) {
                continue;
            }
            DXGI_OUTPUT_DESC od{};
            if (SUCCEEDED(output->GetDesc(&od)) && od.AttachedToDesktop != FALSE) {
                auto& slot       = outputs_[outputCount_];
                slot.outputIndex = oi;
                slot.desktopRect = od.DesktopCoordinates;
                slot.valid       = true;
                ++outputCount_;
            }
            output->Release();
        }
        activeAdapter->Release();
    }

    if (outputCount_ == 0U) {
        Shutdown();
        retryAfterUs_ = nowUs + kRetryBackoffUs;
        return false;
    }

    initialized_ = true;
    return true;
}

DxgiDesktopCapture::AcquireStatus DxgiDesktopCapture::AcquireMonitorFrame(
    const MonitorInfoEntry& mon,
    uint64_t nowUs,
    uint32_t timeoutMs,
    size_t& outSlotIdx
) noexcept {
    outSlotIdx = kMaxMonitors;

    if (!EnsureInitialized(nowUs, mon)) {
        return AcquireStatus::Unavailable;
    }

    const size_t idx = FindOutputForMonitor(mon);
    if (idx >= outputCount_) {
        return AcquireStatus::Unavailable;
    }
    auto& slot = outputs_[idx];

    if (slot.dup == nullptr) {
        if (nowUs < slot.dupRetryAfterUs) {
            return AcquireStatus::Unavailable;
        }
        if (!OpenDuplicationForSlot(slot)) {
            slot.dupRetryAfterUs = nowUs + kRetryBackoffUs;
            return AcquireStatus::Unavailable;
        }
    }

    if (slot.frameAcquired) {
        ReleaseAcquiredFrame(idx);
    }

    DXGI_OUTDUPL_FRAME_INFO frameInfo{};
    IDXGIResource* desktopRes = nullptr;
    const HRESULT hr = slot.dup->AcquireNextFrame(timeoutMs, &frameInfo, &desktopRes);

    if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
        SafeRelease(desktopRes);
        outSlotIdx = idx;
        return AcquireStatus::WaitTimeout;
    }

    if (hr == DXGI_ERROR_ACCESS_LOST ||
        hr == DXGI_ERROR_DEVICE_REMOVED ||
        hr == DXGI_ERROR_DEVICE_RESET ||
        hr == E_ACCESSDENIED) {
        SafeRelease(desktopRes);
        Shutdown();
        retryAfterUs_ = nowUs + kRetryBackoffUs;
        return AcquireStatus::AccessLost;
    }

    if (FAILED(hr) || desktopRes == nullptr) {
        SafeRelease(desktopRes);
        return AcquireStatus::Unavailable;
    }

    // If the very first frame has LastPresentTime == 0, release and drain up to 4 times
    // in case a presented frame is already queued behind it.
    if (frameInfo.LastPresentTime.QuadPart == 0 && !slot.everGotFrame) {
        desktopRes->Release();
        desktopRes = nullptr;
        slot.dup->ReleaseFrame();

        for (int drain = 0; drain < 4; ++drain) {
            DXGI_OUTDUPL_FRAME_INFO nextInfo{};
            IDXGIResource* nextRes = nullptr;
            const HRESULT nextHr = slot.dup->AcquireNextFrame(0U, &nextInfo, &nextRes);
            if (nextHr == DXGI_ERROR_WAIT_TIMEOUT) {
                SafeRelease(nextRes);
                break;
            }
            if (nextHr == DXGI_ERROR_ACCESS_LOST ||
                nextHr == DXGI_ERROR_DEVICE_REMOVED ||
                nextHr == DXGI_ERROR_DEVICE_RESET ||
                nextHr == E_ACCESSDENIED) {
                SafeRelease(nextRes);
                Shutdown();
                retryAfterUs_ = nowUs + kRetryBackoffUs;
                return AcquireStatus::AccessLost;
            }
            if (FAILED(nextHr) || nextRes == nullptr) {
                SafeRelease(nextRes);
                break;
            }
            if (nextInfo.LastPresentTime.QuadPart != 0) {
                frameInfo  = nextInfo;
                desktopRes = nextRes;
                break;
            }
            nextRes->Release();
            slot.dup->ReleaseFrame();
        }

        if (desktopRes == nullptr) {
            outSlotIdx = idx;
            return AcquireStatus::WaitTimeout;
        }
    }

    const bool hadEverGotFrame = slot.everGotFrame;
    const bool hadPixelChange  = (frameInfo.LastPresentTime.QuadPart != 0 || !hadEverGotFrame);

    slot.hasValidDirtyRects = false;
    dirtyRectCount_         = 0U;
    moveRectCount_          = 0U;
    dirtyRectsSlotIdx_      = kMaxMonitors;
    if (hadEverGotFrame && frameInfo.TotalMetadataBufferSize > 0U) {
        const size_t totalBytes = static_cast<size_t>(frameInfo.TotalMetadataBufferSize);
        const size_t maxMoveCount = (std::max<size_t>)(
            64U,
            (totalBytes + sizeof(DXGI_OUTDUPL_MOVE_RECT) - 1U) / sizeof(DXGI_OUTDUPL_MOVE_RECT)
        );
        if (moveRects_.size() < maxMoveCount) {
            moveRects_.resize(maxMoveCount);
        }
        UINT moveRectsSize = 0U;
        const HRESULT moveHr = slot.dup->GetFrameMoveRects(
            static_cast<UINT>(moveRects_.size() * sizeof(DXGI_OUTDUPL_MOVE_RECT)),
            moveRects_.data(),
            &moveRectsSize
        );
        if (SUCCEEDED(moveHr) && (moveRectsSize % sizeof(DXGI_OUTDUPL_MOVE_RECT)) == 0U) {
            const size_t moveCount = static_cast<size_t>(moveRectsSize) / sizeof(DXGI_OUTDUPL_MOVE_RECT);
            const size_t maxDirtyCount = (std::max<size_t>)(
                64U,
                (totalBytes + sizeof(RECT) - 1U) / sizeof(RECT)
            );
            if (dirtyRects_.size() < maxDirtyCount) {
                dirtyRects_.resize(maxDirtyCount);
            }
            UINT dirtyRectsSize = 0U;
            const HRESULT dirtyHr = slot.dup->GetFrameDirtyRects(
                static_cast<UINT>(dirtyRects_.size() * sizeof(RECT)),
                dirtyRects_.data(),
                &dirtyRectsSize
            );
            if (SUCCEEDED(dirtyHr) && (dirtyRectsSize % sizeof(RECT)) == 0U) {
                moveRectCount_          = (std::min)(moveCount, moveRects_.size());
                dirtyRectCount_         = (std::min)(static_cast<size_t>(dirtyRectsSize) / sizeof(RECT), dirtyRects_.size());
                slot.hasValidDirtyRects = true;
                dirtyRectsSlotIdx_      = idx;
            }
        }
    }

    ID3D11Texture2D* desktopTex = nullptr;
    const HRESULT qiHr = desktopRes->QueryInterface(
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void**>(&desktopTex)
    );
    desktopRes->Release();

    if (FAILED(qiHr) || desktopTex == nullptr) {
        slot.dup->ReleaseFrame();
        return AcquireStatus::Unavailable;
    }

    slot.acquiredTex             = desktopTex;
    slot.frameAcquired           = true;
    slot.everGotFrame            = true;
    slot.lastFrameHadPixelChange = hadPixelChange;
    outSlotIdx                   = idx;
    return AcquireStatus::FrameReady;
}

bool DxgiDesktopCapture::TryCopyRoiBatchViaMapDesktopSurface(
    size_t slotIdx,
    const RoiCopyRequest* requests,
    size_t count
) noexcept {
    if (count == 0U || requests == nullptr) {
        return true;
    }
    if (slotIdx >= outputCount_) {
        return false;
    }
    auto& slot = outputs_[slotIdx];
    if (!slot.frameAcquired || slot.dup == nullptr || !slot.inSystemMemory) {
        return false;
    }
    const DXGI_FORMAT fmt = slot.duplDesc.ModeDesc.Format;
    if (fmt != DXGI_FORMAT_B8G8R8A8_UNORM && fmt != DXGI_FORMAT_B8G8R8X8_UNORM) {
        return false;
    }
    if (slot.duplDesc.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
        slot.duplDesc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        return false;
    }

    const int32_t monLeft = static_cast<int32_t>(slot.desktopRect.left);
    const int32_t monTop  = static_cast<int32_t>(slot.desktopRect.top);
    const int32_t surfW   = (slot.duplDesc.ModeDesc.Width > 0U)
        ? static_cast<int32_t>(slot.duplDesc.ModeDesc.Width)
        : static_cast<int32_t>(slot.desktopRect.right - slot.desktopRect.left);
    const int32_t surfH   = (slot.duplDesc.ModeDesc.Height > 0U)
        ? static_cast<int32_t>(slot.duplDesc.ModeDesc.Height)
        : static_cast<int32_t>(slot.desktopRect.bottom - slot.desktopRect.top);
    if (surfW <= 0 || surfH <= 0) {
        return false;
    }

    DXGI_MAPPED_RECT mappedRect{};
    const HRESULT hr = slot.dup->MapDesktopSurface(&mappedRect);
    if (FAILED(hr) || mappedRect.pBits == nullptr || mappedRect.Pitch <= 0) {
        return false;
    }

    const size_t pitch = static_cast<size_t>(mappedRect.Pitch);
    for (size_t i = 0U; i < count; ++i) {
        const auto& req = requests[i];
        if (req.outPatch == nullptr) {
            continue;
        }
        const int32_t localLeft   = std::clamp(req.screenLeft - monLeft, 0, surfW - 1);
        const int32_t localTop    = std::clamp(req.screenTop - monTop, 0, surfH - 1);
        const int32_t localRight  = std::clamp(localLeft + std::clamp(req.reqWidth, 1, kPatchSize), localLeft + 1, surfW);
        const int32_t localBottom = std::clamp(localTop + std::clamp(req.reqHeight, 1, kPatchSize), localTop + 1, surfH);
        const int32_t copyW       = localRight - localLeft;
        const int32_t copyH       = localBottom - localTop;

        if (copyW == 1 && copyH == 1) {
            const uint8_t* srcPx = mappedRect.pBits +
                static_cast<size_t>(localTop) * pitch +
                static_cast<size_t>(localLeft) * 4U;
            uint32_t rawPx = 0U;
            std::memcpy(&rawPx, srcPx, sizeof(rawPx));
            req.outPatch->pixels[0] = rawPx & 0x00FFFFFFU;
        } else {
            for (int32_t y = 0; y < copyH; ++y) {
                const uint8_t* srcRow = mappedRect.pBits +
                    static_cast<size_t>(localTop + y) * pitch +
                    static_cast<size_t>(localLeft) * 4U;
                uint32_t* dstRow = req.outPatch->pixels + static_cast<size_t>(y * kPatchSize);
                CopyRowTo00RRGGBB(fmt, srcRow, dstRow, copyW);
            }
        }

        req.outPatch->originScreenX = monLeft + localLeft;
        req.outPatch->originScreenY = monTop + localTop;
        req.outPatch->width         = copyW;
        req.outPatch->height        = copyH;
        req.outPatch->monitorIndex  = req.monitorIndex;
        req.outPatch->valid         = true;
        req.outPatch->fromDxgi      = true;
    }

    slot.dup->UnMapDesktopSurface();
    return true;
}

bool DxgiDesktopCapture::CopyRoiBatchFromAcquiredFrame(
    size_t slotIdx,
    const RoiCopyRequest* requests,
    size_t count
) noexcept {
    if (count == 0U || requests == nullptr) {
        return true;
    }
    if (!IsReady() || slotIdx >= outputCount_) {
        return false;
    }
    auto& slot = outputs_[slotIdx];
    if (!slot.frameAcquired || slot.acquiredTex == nullptr) {
        return false;
    }

    if (TryCopyRoiBatchViaMapDesktopSurface(slotIdx, requests, count)) {
        return true;
    }

    D3D11_TEXTURE2D_DESC texDesc{};
    slot.acquiredTex->GetDesc(&texDesc);
    if (texDesc.Width == 0U || texDesc.Height == 0U || !IsSupportedFormat(texDesc.Format)) {
        return false;
    }
    if (!EnsureStagingTextureFormat(texDesc.Format)) {
        return false;
    }

    const int32_t monLeft = static_cast<int32_t>(slot.desktopRect.left);
    const int32_t monTop  = static_cast<int32_t>(slot.desktopRect.top);
    const int32_t texW    = static_cast<int32_t>(texDesc.Width);
    const int32_t texH    = static_cast<int32_t>(texDesc.Height);
    const size_t  bpp     = BytesPerPixelForFormat(texDesc.Format);

    struct BatchSlotInfo {
        int32_t     localLeft{0};
        int32_t     localTop{0};
        int32_t     copyW{0};
        int32_t     copyH{0};
        uint8_t     monitorIndex{0};
        PixelPatch* outPatch{nullptr};
    };

    size_t base = 0U;
    while (base < count) {
        bool all1x1 = (atomicStagingTex_ != nullptr);
        if (all1x1) {
            const size_t probeCount = (std::min)(kMaxAtomicBatch, count - base);
            for (size_t k = 0U; k < probeCount; ++k) {
                const auto& req = requests[base + k];
                if (req.reqWidth != 1 || req.reqHeight != 1) {
                    all1x1 = false;
                    break;
                }
            }
        }

        if (all1x1) {
            const size_t chunkCount = (std::min)(kMaxAtomicBatch, count - base);


            for (size_t k = 0U; k < chunkCount; ++k) {
                const auto& req = requests[base + k];
                if (req.outPatch == nullptr) {
                    continue;
                }
                const int32_t localLeft = std::clamp(req.screenLeft - monLeft, 0, texW - 1);
                const int32_t localTop  = std::clamp(req.screenTop - monTop, 0, texH - 1);

                D3D11_BOX srcBox{};
                srcBox.left   = static_cast<UINT>(localLeft);
                srcBox.top    = static_cast<UINT>(localTop);
                srcBox.front  = 0U;
                srcBox.right  = static_cast<UINT>(localLeft + 1);
                srcBox.bottom = static_cast<UINT>(localTop + 1);
                srcBox.back   = 1U;

                context_->CopySubresourceRegion(
                    atomicStagingTex_,
                    0U,
                    static_cast<UINT>(k),
                    0U,
                    0U,
                    slot.acquiredTex,
                    0U,
                    &srcBox
                );

                // Carry the clipped origin on the destination patch.
                if (req.outPatch) {
                    req.outPatch->originScreenX = monLeft + localLeft;
                    req.outPatch->originScreenY = monTop + localTop;
                }
            }

            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT mapHr = MapStagingWithSpin(atomicStagingTex_, 250ULL, mapped);
            if (FAILED(mapHr) || mapped.pData == nullptr) {
                return false;
            }

            const auto* baseBytes = static_cast<const uint8_t*>(mapped.pData);
            for (size_t k = 0U; k < chunkCount; ++k) {
                const auto& info = requests[base + k];
                if (info.outPatch == nullptr) {
                    continue;
                }
                const uint8_t* srcPx = baseBytes + k * bpp;
                if (texDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                    texDesc.Format == DXGI_FORMAT_B8G8R8X8_UNORM ||
                    texDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
                    uint32_t rawPx = 0U;
                    std::memcpy(&rawPx, srcPx, sizeof(rawPx));
                    info.outPatch->pixels[0] = rawPx & 0x00FFFFFFU;
                } else {
                    CopyRowTo00RRGGBB(texDesc.Format, srcPx, info.outPatch->pixels, 1);
                }

                info.outPatch->width         = 1;
                info.outPatch->height        = 1;
                info.outPatch->monitorIndex  = info.monitorIndex;
                info.outPatch->valid         = true;
                info.outPatch->fromDxgi      = true;
            }

            context_->Unmap(atomicStagingTex_, 0U);
            base += chunkCount;
            continue;
        }

        const size_t chunkCount = (std::min)(kMaxBatchRois, count - base);
        std::array<BatchSlotInfo, kMaxBatchRois> batchInfo{};

        for (size_t k = 0U; k < chunkCount; ++k) {
            const auto& req = requests[base + k];
            if (req.outPatch == nullptr) {
                continue;
            }
            const int32_t localLeft   = std::clamp(req.screenLeft - monLeft, 0, texW - 1);
            const int32_t localTop    = std::clamp(req.screenTop - monTop, 0, texH - 1);
            const int32_t localRight  = std::clamp(localLeft + std::clamp(req.reqWidth, 1, kPatchSize), localLeft + 1, texW);
            const int32_t localBottom = std::clamp(localTop + std::clamp(req.reqHeight, 1, kPatchSize), localTop + 1, texH);
            const int32_t copyW       = localRight - localLeft;
            const int32_t copyH       = localBottom - localTop;

            D3D11_BOX srcBox{};
            srcBox.left   = static_cast<UINT>(localLeft);
            srcBox.top    = static_cast<UINT>(localTop);
            srcBox.front  = 0U;
            srcBox.right  = static_cast<UINT>(localRight);
            srcBox.bottom = static_cast<UINT>(localBottom);
            srcBox.back   = 1U;

            context_->CopySubresourceRegion(
                stagingTex_,
                0U,
                static_cast<UINT>(k * static_cast<size_t>(kPatchSize)),
                0U,
                0U,
                slot.acquiredTex,
                0U,
                &srcBox
            );

            batchInfo[k] = BatchSlotInfo{
                localLeft,
                localTop,
                copyW,
                copyH,
                req.monitorIndex,
                req.outPatch
            };
        }

        D3D11_MAPPED_SUBRESOURCE mapped{};
        const HRESULT mapHr = MapStagingWithSpin(stagingTex_, 150ULL, mapped);
        if (FAILED(mapHr) || mapped.pData == nullptr) {
            return false;
        }

        const auto* baseBytes = static_cast<const uint8_t*>(mapped.pData);
        for (size_t k = 0U; k < chunkCount; ++k) {
            const auto& info = batchInfo[k];
            if (info.outPatch == nullptr) {
                continue;
            }
            const size_t atlasByteOffset = k * static_cast<size_t>(kPatchSize) * bpp;
            for (int32_t y = 0; y < info.copyH; ++y) {
                const uint8_t* srcRow = baseBytes + static_cast<size_t>(y) * mapped.RowPitch + atlasByteOffset;
                uint32_t*      dstRow = info.outPatch->pixels + static_cast<size_t>(y * kPatchSize);
                CopyRowTo00RRGGBB(texDesc.Format, srcRow, dstRow, info.copyW);
            }

            info.outPatch->originScreenX = monLeft + info.localLeft;
            info.outPatch->originScreenY = monTop + info.localTop;
            info.outPatch->width         = info.copyW;
            info.outPatch->height        = info.copyH;
            info.outPatch->monitorIndex  = info.monitorIndex;
            info.outPatch->valid         = true;
            info.outPatch->fromDxgi      = true;
        }

        context_->Unmap(stagingTex_, 0U);
        base += chunkCount;
    }

    return true;
}

bool DxgiDesktopCapture::CopyRoiFromAcquiredFrame(
    size_t slotIdx,
    int32_t screenLeft,
    int32_t screenTop,
    int32_t reqWidth,
    int32_t reqHeight,
    PixelPatch& outPatch
) noexcept {
    RoiCopyRequest req{};
    req.screenLeft   = screenLeft;
    req.screenTop    = screenTop;
    req.reqWidth     = reqWidth;
    req.reqHeight    = reqHeight;
    req.monitorIndex = outPatch.monitorIndex;
    req.outPatch     = &outPatch;
    return CopyRoiBatchFromAcquiredFrame(slotIdx, &req, 1U);
}

void DxgiDesktopCapture::ReleaseAcquiredFrame(size_t slotIdx) noexcept {
    if (slotIdx >= outputCount_) {
        return;
    }
    auto& slot = outputs_[slotIdx];
    SafeRelease(slot.acquiredTex);
    if (slot.frameAcquired && slot.dup != nullptr) {
        slot.dup->ReleaseFrame();
        slot.frameAcquired = false;
    }
}

HRESULT DxgiDesktopCapture::MapStagingWithSpin(
    ID3D11Texture2D* tex,
    uint64_t spinBudgetUs,
    D3D11_MAPPED_SUBRESOURCE& outMapped
) noexcept {
    if (readbackFence_ != nullptr) {
        context_->End(readbackFence_);
        context_->Flush();

        BOOL signaled = FALSE;
        HRESULT qHr = context_->GetData(
            readbackFence_,
            &signaled,
            sizeof(signaled),
            D3D11_ASYNC_GETDATA_DONOTFLUSH
        );
        if (qHr == S_FALSE) {
            const uint64_t spinStartUs = QueryMonotonicUs();
            uint32_t iter = 0U;
            while (qHr == S_FALSE) {
                _mm_pause();
                ++iter;
                if ((iter & 7U) == 0U && (QueryMonotonicUs() - spinStartUs) >= spinBudgetUs) {
                    break;
                }
                qHr = context_->GetData(
                    readbackFence_,
                    &signaled,
                    sizeof(signaled),
                    D3D11_ASYNC_GETDATA_DONOTFLUSH
                );
            }
        }
        if (qHr == S_OK && signaled != FALSE) {
            const HRESULT fastHr = context_->Map(tex, 0U, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &outMapped);
            if (fastHr != DXGI_ERROR_WAS_STILL_DRAWING) {
                return fastHr;
            }
        }
        return context_->Map(tex, 0U, D3D11_MAP_READ, 0U, &outMapped);
    }

    context_->Flush();
    HRESULT mapHr = context_->Map(tex, 0U, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &outMapped);
    if (mapHr == DXGI_ERROR_WAS_STILL_DRAWING) {
        const uint64_t spinStartUs = QueryMonotonicUs();
        uint32_t iter = 0U;
        while (mapHr == DXGI_ERROR_WAS_STILL_DRAWING) {
            _mm_pause();
            ++iter;
            if ((iter & 15U) == 0U && (QueryMonotonicUs() - spinStartUs) >= spinBudgetUs) {
                break;
            }
            mapHr = context_->Map(tex, 0U, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &outMapped);
        }
        if (mapHr == DXGI_ERROR_WAS_STILL_DRAWING) {
            mapHr = context_->Map(tex, 0U, D3D11_MAP_READ, 0U, &outMapped);
        }
    }
    return mapHr;
}

bool DxgiDesktopCapture::IsSupportedFormat(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return true;
        default:
            return false;
    }
}

size_t DxgiDesktopCapture::BytesPerPixelForFormat(DXGI_FORMAT fmt) noexcept {
    return (fmt == DXGI_FORMAT_R16G16B16A16_FLOAT) ? 8U : 4U;
}

float DxgiDesktopCapture::HalfToFloat(uint16_t h) noexcept {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000U) << 16U;
    const uint32_t exp  = (h >> 10U) & 0x1FU;
    const uint32_t mant = h & 0x03FFU;
    uint32_t bits = 0U;
    if (exp == 0U) {
        if (mant == 0U) {
            bits = sign;
        } else {
            uint32_t m = mant;
            uint32_t e = 127U - 15U + 1U;
            while ((m & 0x0400U) == 0U) {
                m <<= 1U;
                --e;
            }
            m &= 0x03FFU;
            bits = sign | (e << 23U) | (m << 13U);
        }
    } else if (exp == 31U) {
        bits = sign | 0x7F800000U | (mant << 13U);
    } else {
        bits = sign | ((exp + (127U - 15U)) << 23U) | (mant << 13U);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

uint8_t DxgiDesktopCapture::LinearToSrgbByte(float lin) noexcept {
    if (!(lin > 0.0f)) {
        return 0U;
    }
    const float c = (lin >= 1.0f) ? 1.0f : lin;
    const float s = (c <= 0.0031308f)
        ? (12.92f * c)
        : (1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f);
    return static_cast<uint8_t>(std::clamp<long>(std::lround(s * 255.0f), 0L, 255L));
}

void DxgiDesktopCapture::CopyRowTo00RRGGBB(
    DXGI_FORMAT fmt,
    const uint8_t* srcRow,
    uint32_t* dstRow,
    int32_t width
) noexcept {
    switch (fmt) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: {
            const auto* px = reinterpret_cast<const uint32_t*>(srcRow);
            for (int32_t x = 0; x < width; ++x) {
                dstRow[x] = px[x] & 0x00FFFFFFU;
            }
            break;
        }
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: {
            const auto* px = reinterpret_cast<const uint32_t*>(srcRow);
            for (int32_t x = 0; x < width; ++x) {
                const uint32_t v = px[x];
                const uint32_t r = v & 0xFFU;
                const uint32_t g = (v >> 8U) & 0xFFU;
                const uint32_t b = (v >> 16U) & 0xFFU;
                dstRow[x] = (r << 16U) | (g << 8U) | b;
            }
            break;
        }
        case DXGI_FORMAT_R10G10B10A2_UNORM: {
            const auto* px = reinterpret_cast<const uint32_t*>(srcRow);
            for (int32_t x = 0; x < width; ++x) {
                const uint32_t v  = px[x];
                const uint32_t r  = ((v & 0x3FFU) * 255U + 511U) / 1023U;
                const uint32_t g  = (((v >> 10U) & 0x3FFU) * 255U + 511U) / 1023U;
                const uint32_t b  = (((v >> 20U) & 0x3FFU) * 255U + 511U) / 1023U;
                dstRow[x] = (r << 16U) | (g << 8U) | b;
            }
            break;
        }
        case DXGI_FORMAT_R16G16B16A16_FLOAT: {
            const auto* px = reinterpret_cast<const uint16_t*>(srcRow);
            for (int32_t x = 0; x < width; ++x) {
                const uint8_t r = LinearToSrgbByte(HalfToFloat(px[x * 4 + 0]));
                const uint8_t g = LinearToSrgbByte(HalfToFloat(px[x * 4 + 1]));
                const uint8_t b = LinearToSrgbByte(HalfToFloat(px[x * 4 + 2]));
                dstRow[x] = (static_cast<uint32_t>(r) << 16U) |
                            (static_cast<uint32_t>(g) << 8U) |
                            static_cast<uint32_t>(b);
            }
            break;
        }
        default:
            break;
    }
}

bool DxgiDesktopCapture::EnsureStagingTextureFormat(DXGI_FORMAT fmt) noexcept {
    if (stagingTex_ != nullptr && atomicStagingTex_ != nullptr && stagingFormat_ == fmt) {
        return true;
    }
    if (device_ == nullptr || !IsSupportedFormat(fmt)) {
        return false;
    }
    SafeRelease(atomicStagingTex_);
    SafeRelease(stagingTex_);

    D3D11_TEXTURE2D_DESC stDesc{};
    stDesc.Width              = static_cast<UINT>(kPatchSize * static_cast<int32_t>(kMaxBatchRois));
    stDesc.Height             = static_cast<UINT>(kPatchSize);
    stDesc.MipLevels          = 1U;
    stDesc.ArraySize          = 1U;
    stDesc.Format             = fmt;
    stDesc.SampleDesc.Count   = 1U;
    stDesc.SampleDesc.Quality = 0U;
    stDesc.Usage              = D3D11_USAGE_STAGING;
    stDesc.BindFlags          = 0U;
    stDesc.CPUAccessFlags     = D3D11_CPU_ACCESS_READ;
    stDesc.MiscFlags          = 0U;

    const HRESULT hr = device_->CreateTexture2D(&stDesc, nullptr, &stagingTex_);
    if (FAILED(hr) || stagingTex_ == nullptr) {
        SafeRelease(stagingTex_);
        return false;
    }

    D3D11_TEXTURE2D_DESC atomDesc = stDesc;
    atomDesc.Width                = static_cast<UINT>(kMaxAtomicBatch);
    atomDesc.Height               = 1U;
    const HRESULT atomHr          = device_->CreateTexture2D(&atomDesc, nullptr, &atomicStagingTex_);
    if (FAILED(atomHr) || atomicStagingTex_ == nullptr) {
        SafeRelease(atomicStagingTex_);
    }

    stagingFormat_ = fmt;
    return true;
}

size_t DxgiDesktopCapture::FindOutputForMonitor(const MonitorInfoEntry& mon) const noexcept {
    for (size_t i = 0; i < outputCount_; ++i) {
        if (!outputs_[i].valid) {
            continue;
        }
        const RECT& r = outputs_[i].desktopRect;
        if (r.left == mon.left && r.top == mon.top) {
            return i;
        }
    }
    const int32_t cx = mon.left + mon.width / 2;
    const int32_t cy = mon.top + mon.height / 2;
    for (size_t i = 0; i < outputCount_; ++i) {
        if (!outputs_[i].valid) {
            continue;
        }
        const RECT& r = outputs_[i].desktopRect;
        if (cx >= r.left && cx < r.right && cy >= r.top && cy < r.bottom) {
            return i;
        }
    }
    return kMaxMonitors;
}

bool DxgiDesktopCapture::OpenDuplicationForSlot(OutputSlot& slot) noexcept {
    if (device_ == nullptr) {
        return false;
    }
    IDXGIDevice* dxgiDevice = nullptr;
    if (FAILED(device_->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDevice))) ||
        dxgiDevice == nullptr) {
        return false;
    }

    IDXGIAdapter* adapter = nullptr;
    const HRESULT adHr    = dxgiDevice->GetAdapter(&adapter);
    dxgiDevice->Release();
    if (FAILED(adHr) || adapter == nullptr) {
        return false;
    }

    IDXGIOutput* output = nullptr;
    const HRESULT outHr = adapter->EnumOutputs(slot.outputIndex, &output);
    adapter->Release();
    if (FAILED(outHr) || output == nullptr) {
        return false;
    }

    HRESULT dupHr = E_FAIL;
#ifdef __IDXGIOutput5_INTERFACE_DEFINED__
    {
        IDXGIOutput5* output5 = nullptr;
        if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput5), reinterpret_cast<void**>(&output5))) &&
            output5 != nullptr) {
            const DXGI_FORMAT preferredFormats[1] = { DXGI_FORMAT_B8G8R8A8_UNORM };
            dupHr = output5->DuplicateOutput1(
                device_,
                0U,
                1U,
                preferredFormats,
                &slot.dup
            );
            output5->Release();
        }
    }
#endif
    if (FAILED(dupHr) || slot.dup == nullptr) {
        SafeRelease(slot.dup);
        IDXGIOutput1* output1 = nullptr;
        if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&output1))) &&
            output1 != nullptr) {
            dupHr = output1->DuplicateOutput(device_, &slot.dup);
            output1->Release();
        }
    }
    output->Release();

    if (FAILED(dupHr) || slot.dup == nullptr) {
        SafeRelease(slot.dup);
        return false;
    }
    slot.duplDesc = DXGI_OUTDUPL_DESC{};
    slot.dup->GetDesc(&slot.duplDesc);
    slot.inSystemMemory          = (slot.duplDesc.DesktopImageInSystemMemory != FALSE);
    slot.hasValidDirtyRects      = false;
    slot.everGotFrame            = false;
    slot.lastFrameHadPixelChange = false;
    return true;
}

} // namespace mask::triggers::pixel_internal
