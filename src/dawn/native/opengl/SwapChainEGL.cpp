// Copyright 2024 The Dawn & Tint Authors
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice, this
//    list of conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright notice,
//    this list of conditions and the following disclaimer in the documentation
//    and/or other materials provided with the distribution.
//
// 3. Neither the name of the copyright holder nor the names of its
//    contributors may be used to endorse or promote products derived from
//    this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
// DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
// FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
// DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
// SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
// CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
// OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include "src/dawn/native/opengl/SwapChainEGL.h"

#include <utility>

#include "src/dawn/common/Math.h"
#include "src/dawn/native/ChainUtils.h"
#include "src/dawn/native/Surface.h"
#include "src/dawn/native/opengl/ContextEGL.h"
#include "src/dawn/native/opengl/DeviceGL.h"
#include "src/dawn/native/opengl/DisplayEGL.h"
#include "src/dawn/native/opengl/PhysicalDeviceGL.h"
#include "src/dawn/native/opengl/TextureGL.h"
#include "src/dawn/native/opengl/UtilsEGL.h"
#include "src/dawn/native/opengl/UtilsGL.h"
#include "src/utils/log.h"

namespace dawn::native::opengl {

// static
ResultOrError<Ref<SwapChainEGL>> SwapChainEGL::Create(Device* device,
                                                      Surface* surface,
                                                      SwapChainBase* previousSwapChain,
                                                      const SurfaceConfiguration* config) {
    Ref<SwapChainEGL> swapchain = AcquireRef(new SwapChainEGL(device, surface, config));
    DAWN_TRY(swapchain->Initialize(previousSwapChain));
    return swapchain;
}

SwapChainEGL::SwapChainEGL(DeviceBase* dev, Surface* sur, const SurfaceConfiguration* config)
    : SwapChainBase(dev, sur, config) {}

SwapChainEGL::~SwapChainEGL() {
    // DetachFromSurfaceImpl, or Initialize when it fails, deletes or hands over the framebuffer.
    DAWN_ASSERT(mBlitFbo == 0);
}

void SwapChainEGL::DeleteBlitFramebuffer() {
    if (mBlitFbo == 0) {
        return;
    }
    GLuint fbo = mBlitFbo;
    mBlitFbo = 0;
    ToBackend(GetDevice())->DeferDeleteFramebuffer(fbo);
}

MaybeError SwapChainEGL::Initialize(SwapChainBase* previousSwapChain) {
    const Device* device = ToBackend(GetDevice());

    if (previousSwapChain != nullptr) {
        // TODO(crbug.com/dawn/269): figure out what should happen when surfaces are used by
        // multiple backends one after the other. It probably needs to block until the backend
        // and GPU are completely finished with the previous swapchain.
        DAWN_INVALID_IF(previousSwapChain->GetBackendType() != GetBackendType(),
                        "OpenGL SwapChain cannot switch backend types from %s to %s.",
                        previousSwapChain->GetBackendType(), GetBackendType());

        // TODO(crbug.com/dawn/269): figure out what should happen when surfaces are used by
        // a different EGL display. We probably need to block until the GPU is completely
        // finished with the previous work, and then a bit more.
        DAWN_INVALID_IF(
            previousSwapChain->GetDevice()->GetPhysicalDevice() != device->GetPhysicalDevice(),
            "OpenGL SwapChain cannot switch between contexts for %s and %s.",
            previousSwapChain->GetDevice(), device);

        // The EGLSurface created depends on the format; only reuse it if we have the same one.
        if (previousSwapChain->GetFormat() == GetFormat()) {
            SwapChainEGL* previousEGLSwapChain =
                reinterpret_cast<SwapChainEGL*>(ToBackend(previousSwapChain));
            std::swap(previousEGLSwapChain->mEGLSurface, mEGLSurface);
            mWindowHasDepthStencil = previousEGLSwapChain->mWindowHasDepthStencil;
        }

        // Framebuffers are not shared between GL contexts, so only a swapchain of the same device
        // can take over the blit framebuffer; deleting it could block (see PresentImpl).
        if (previousSwapChain->GetDevice() == GetDevice()) {
            SwapChainEGL* previousEGLSwapChain =
                reinterpret_cast<SwapChainEGL*>(ToBackend(previousSwapChain));
            std::swap(previousEGLSwapChain->mBlitFbo, mBlitFbo);
        }

        previousSwapChain->DetachFromSurface();
    }

    const DisplayEGL* display = ToBackend(device->GetPhysicalDevice())->GetDisplay();

    // Create the EGLSurface if needed. A swapchain that fails here is never attached, so
    // DetachFromSurfaceImpl will not run for it: delete a framebuffer it took over.
    if (mEGLSurface == EGL_NO_SURFACE) {
        MaybeError created = CreateEGLSurface(display);
        if (created.IsError()) {
            DeleteBlitFramebuffer();
            return created;
        }
    }

    EGLint swapInterval = GetPresentMode() == wgpu::PresentMode::Immediate ? 0 : 1;
    display->egl->SwapInterval(display->GetDisplay(), swapInterval);

#if DAWN_PLATFORM_IS(ANDROID)
    // Copies may read the frame (they read the backing texture); nothing else but render passes
    // may use it.
    if (GetSurface()->GetType() == Surface::Type::AndroidWindow &&
        GetDevice()->IsToggleEnabled(Toggle::GLDrawSwapChainIntoWindow)) {
        bool eligible = IsSubset(GetUsage(),
                                 wgpu::TextureUsage::RenderAttachment | wgpu::TextureUsage::CopySrc);
        mDirect = eligible;
        InfoLog() << "SwapChainEGL " << GetWidth() << "x" << GetHeight() << " "
                  << (mDirect ? "draws into the window" : "blits into the window")
                  << (eligible ? "" : " (usage other than RenderAttachment|CopySrc)")
                  << ", window depth-stencil: " << (mWindowHasDepthStencil ? "D24S8" : "none");
    }
#endif  // DAWN_PLATFORM_IS(ANDROID)

    return {};
}

void SwapChainEGL::DeleteBackingTexture() {
    GLuint texture = mAlias.backingTexture;
    GLuint framebuffer = mAlias.copyFramebuffer;
    mAlias.backingTexture = 0;
    mAlias.copyFramebuffer = 0;
    if (texture == 0 && framebuffer == 0) {
        return;
    }
    IgnoreErrors(ToBackend(GetDevice())
                     ->EnqueueGL([texture, framebuffer](const OpenGLFunctions& gl) -> MaybeError {
                         if (texture != 0) {
                             DAWN_GL_TRY_IGNORE_ERRORS(gl, DeleteTextures(1, &texture));
                         }
                         if (framebuffer != 0) {
                             DAWN_GL_TRY_IGNORE_ERRORS(gl, DeleteFramebuffers(1, &framebuffer));
                         }
                         return {};
                     }));
}

MaybeError SwapChainEGL::EndFrameInWindow(const OpenGLFunctions& gl) {
    if (!mFrameInWindow) {
        return {};
    }
    mFrameInWindow = false;
    MaybeError released = ReleaseWindowDepthStencil(gl, &mAlias);
    if (mTexture != nullptr) {
        mTexture->SetDefaultFramebufferAlias(nullptr);
    }
    ToBackend(GetDevice())->GetContext()->SetFrameSurface(EGL_NO_SURFACE);
    return released;
}

MaybeError SwapChainEGL::PresentImpl() {
    Device* device = ToBackend(GetDevice());
    EGLDisplay display = device->GetEGLDisplay();
    const EGLFunctions& egl = device->GetEGL(false);

    if (!mFrameInWindow) {
        // Flush deferred texture creation/clears before ensuring lazy initialization and blitting.
        MaybeError flushErr = device->FlushPendingGLCommands();
        // Drop any fallback slot whose deferred GL creation was discarded by an earlier error
        // (either in this flush or an earlier Submit/Tick/retirement drain).
        for (Ref<Texture>& slot : mStorage) {
            if (slot != nullptr &&
                (slot->IsCreationDropped() || slot->GetCreatedTextureHandle() == 0)) {
                slot->APIDestroy();
                slot = nullptr;
            }
        }
        if (flushErr.IsError() || mTexture->IsCreationDropped() ||
            mTexture->GetCreatedTextureHandle() == 0) {
            mTexture->APIDestroy();
            mTexture = nullptr;
            mTextureView = nullptr;
            ForgetDestroyedCurrentTexture();
            if (flushErr.IsError()) {
                return flushErr;
            }
            return DAWN_VALIDATION_ERROR(
                "Fallback swapchain texture storage creation was dropped by an earlier error.");
        }
    }

    // Do the reverse-Y blit from the fake surface texture to the default framebuffer.
    {
        auto surfaceCurrent = device->GetContext()->SetCurrentSurfaceScope(mEGLSurface);
        EGLint surfaceWidth;
        EGLint surfaceHeight;
        DAWN_TRY(CheckEGL(egl, egl.QuerySurface(display, mEGLSurface, EGL_WIDTH, &surfaceWidth),
                          "getting surface width"));
        DAWN_TRY(CheckEGL(egl, egl.QuerySurface(display, mEGLSurface, EGL_HEIGHT, &surfaceHeight),
                          "getting surface height"));

        const OpenGLFunctions& gl = device->GetGL();

        if (mFrameInWindow) {
            if (!mAlias.contentInWindow && mAlias.contentInTexture) {
                DAWN_TRY(CopyWindowColor(gl, &mAlias, /*toWindow=*/true));
            }
            DAWN_TRY(EndFrameInWindow(gl));
            egl.SwapBuffers(display, mEGLSurface);
            mTexture->APIDestroy();
            mTexture = nullptr;
            mTextureView = nullptr;
            return {};
        }

        // Reused fallback storage carries the pixels from two frames ago: lazy-clear if untouched
        // or discarded before blitting to the window.
        DAWN_TRY(
            mTexture->EnsureSubresourceContentInitialized(gl, mTexture->GetAllSubresources()));

        // The blit framebuffer is kept across presents (and handed to the next swapchain of this
        // device on reconfigure): some drivers (PowerVR GE8320) block in glDeleteFramebuffers
        // until the GPU has finished the frame, which stalled every present by up to a frame.
        if (mBlitFbo == 0) {
            DAWN_GL_TRY(gl, GenFramebuffers(1, &mBlitFbo));
        }
        DAWN_GL_TRY(gl, BindFramebuffer(GL_READ_FRAMEBUFFER, mBlitFbo));
        DAWN_TRY(mTextureView->BindToFramebuffer(gl, GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0));
        DAWN_TRY(CheckFramebufferComplete(gl, GL_READ_FRAMEBUFFER));

        DAWN_GL_TRY(gl, BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0));
        DAWN_GL_TRY(gl, Scissor(0, 0, surfaceWidth, surfaceHeight));
        // With gl_draw_swapchain_into_window the window takes the texture's rows as they are.
        GLint top = mDirect ? 0 : surfaceHeight;
        GLint bottom = mDirect ? surfaceHeight : 0;
        DAWN_GL_TRY(gl, BlitFramebuffer(0, 0, mTexture->GetWidth(Aspect::Color),
                                        mTexture->GetHeight(Aspect::Color), 0, top, surfaceWidth,
                                        bottom, GL_COLOR_BUFFER_BIT, GL_LINEAR));

        // Detached so the kept framebuffer does not hold this frame's texture alive.
        DAWN_GL_TRY(gl, FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                             GL_TEXTURE_2D, 0, 0));
        DAWN_GL_TRY(gl, BindFramebuffer(GL_READ_FRAMEBUFFER, 0));
    }

    egl.SwapBuffers(display, mEGLSurface);

    mTexture->APIDestroy();
    mTexture = nullptr;
    mTextureView = nullptr;

    return {};
}

ResultOrError<SwapChainTextureInfo> SwapChainEGL::GetCurrentTextureImpl() {
    TextureDescriptor desc = GetSwapChainBaseTextureDescriptor(this);
    Ref<TextureBase> texture;
    Ref<TextureViewBase> view;

    bool drawIntoWindow = false;
    if (mDirect) {
        Device* device = ToBackend(GetDevice());
        const EGLFunctions& egl = device->GetEGL(false);
        EGLint surfaceWidth = 0;
        EGLint surfaceHeight = 0;
        DAWN_TRY(CheckEGL(egl,
                          egl.QuerySurface(device->GetEGLDisplay(), mEGLSurface, EGL_WIDTH,
                                           &surfaceWidth),
                          "getting surface width"));
        DAWN_TRY(CheckEGL(egl,
                          egl.QuerySurface(device->GetEGLDisplay(), mEGLSurface, EGL_HEIGHT,
                                           &surfaceHeight),
                          "getting surface height"));
        // A window not yet resized to the configuration takes this frame through a scaling blit.
        drawIntoWindow = static_cast<uint32_t>(surfaceWidth) == GetWidth() &&
                         static_cast<uint32_t>(surfaceHeight) == GetHeight();
    }

    if (drawIntoWindow) {
        DAWN_TRY(RetireFallbackStorage());
        Device* device = ToBackend(GetDevice());
        // The backing texture outlives the frame: only render passes that cannot draw into the
        // window, and copies that read the frame, touch it.
        if (mAlias.backingTexture == 0 || mAlias.width != GetWidth() ||
            mAlias.height != GetHeight()) {
            DeleteBackingTexture();
            const OpenGLFunctions& gl = device->GetGL();
            const GLFormat& glFormat =
                device->GetGLFormat(device->GetValidInternalFormat(GetFormat()));
            DAWN_GL_TRY(gl, GenTextures(1, &mAlias.backingTexture));
            DAWN_GL_TRY(gl, BindTexture(GL_TEXTURE_2D, mAlias.backingTexture));
            DAWN_GL_TRY(gl, TexStorage2D(GL_TEXTURE_2D, 1, glFormat.internalFormat, GetWidth(),
                                         GetHeight()));
            DAWN_GL_TRY(gl, TexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0));
            mAlias.width = GetWidth();
            mAlias.height = GetHeight();
        }
        mAlias.windowHasDepthStencil = mWindowHasDepthStencil;
        mAlias.contentInWindow = false;
        mAlias.contentInTexture = false;

        Ref<Texture> frame = AcquireRef(
            new Texture(device, Unpack(&desc), mAlias.backingTexture, OwnsHandle::No));
        frame->SetDefaultFramebufferAlias(&mAlias);
        texture = std::move(frame);
        device->GetContext()->SetFrameSurface(mEGLSurface);
        mFrameInWindow = true;
    } else {
        if (mTexture != nullptr && mTexture->IsCreationDropped()) {
            mTexture->APIDestroy();
            mTexture = nullptr;
            mTextureView = nullptr;
        }
        for (Ref<Texture>& slot : mStorage) {
            if (slot != nullptr && slot->IsCreationDropped()) {
                slot->APIDestroy();
                slot = nullptr;
            }
        }
        // Keep the storage, but give each frame its own texture lifetime and clear state.
        Ref<Texture>& storage = mStorage[mNextStorage];
        mNextStorage = (mNextStorage + 1) % mStorage.size();
        if (storage == nullptr) {
            Ref<TextureBase> created;
            DAWN_TRY_ASSIGN(created, GetDevice()->CreateTexture(&desc));
            storage = ToBackend(created);
        }
        texture = Texture::CreateAlias(ToBackend(GetDevice()), Unpack(&desc), storage);
    }
    DAWN_TRY_ASSIGN(view, GetDevice()->CreateTextureView(texture.Get()));

    mTexture = std::move(ToBackend(texture));
    mTextureView = std::move(ToBackend(view));

    SwapChainTextureInfo info;
    info.texture = mTexture;
    // TODO(dawn:2320): Check for optimality
    info.status = wgpu::SurfaceGetCurrentTextureStatus::SuccessOptimal;
    return info;
}

bool SwapChainEGL::IsCurrentTextureInvalidated() const {
    return mTexture != nullptr && mTexture->IsCreationDropped();
}

MaybeError SwapChainEGL::PrepareForRecycling() {
    auto deviceGuard = GetDevice()->GetGuard();
    return RetireFallbackStorage();
}

MaybeError SwapChainEGL::RetireFallbackStorage() {
    if (mStorage[0] == nullptr && mStorage[1] == nullptr) {
        return {};
    }
    DAWN_ASSERT(!mFrameInWindow);
    Device* device = ToBackend(GetDevice());
    // Hold one current context across both drains so deleting the retiring fallback textures
    // cannot fail on a second context bind after draining prior pending work.
    ResultOrError<ContextEGL::ScopedMakeCurrent> maybeContext = device->GetContext()->MakeCurrent();
    if (maybeContext.IsError()) {
        AbandonFrameTexturesWithoutContext();
        return maybeContext.AcquireError();
    }
    ContextEGL::ScopedMakeCurrent scopedCurrentContext = maybeContext.AcquireSuccess();
    MaybeError prior = device->FlushPendingGLCommands();
    ReleaseFrameTextures();
    MaybeError retired = device->FlushPendingGLCommands();
    MaybeError endErr = scopedCurrentContext.End();
    // Preserve every error on the owning device without using IgnoreErrors (which asserts on OOM
    // and would silently discard DeviceLost behind an earlier Validation error).
    MaybeError result;
    auto keep = [&](MaybeError err) {
        if (err.IsError()) {
            if (result.IsError()) {
                [[maybe_unused]] bool consumed = device->ConsumedError(std::move(result));
            }
            result = std::move(err);
        }
    };
    keep(std::move(prior));
    keep(std::move(retired));
    keep(std::move(endErr));
    return result;
}

void SwapChainEGL::DetachFromSurfaceImpl() {
    if (mFrameInWindow) {
        IgnoreErrors(EndFrameInWindow(ToBackend(GetDevice())->GetGL()));
    }
    DeleteBackingTexture();

    if (mEGLSurface != EGL_NO_SURFACE) {
        Device* device = ToBackend(GetDevice());
        const EGLFunctions& egl = device->GetEGL(false);
        if (egl.GetCurrentSurface(EGL_DRAW) == mEGLSurface ||
            egl.GetCurrentSurface(EGL_READ) == mEGLSurface) {
            egl.MakeCurrent(device->GetEGLDisplay(), EGL_NO_SURFACE, EGL_NO_SURFACE,
                            EGL_NO_CONTEXT);
        }
        egl.DestroySurface(device->GetEGLDisplay(), mEGLSurface);
        mEGLSurface = EGL_NO_SURFACE;
    }

    DeleteBlitFramebuffer();
    if (!mFrameInWindow && (mStorage[0] != nullptr || mStorage[1] != nullptr)) {
        Device* device = ToBackend(GetDevice());
        ResultOrError<ContextEGL::ScopedMakeCurrent> maybeContext =
            device->GetContext()->MakeCurrent();
        if (maybeContext.IsError()) {
            [[maybe_unused]] auto ignored = maybeContext.AcquireError();
            AbandonFrameTexturesWithoutContext();
            return;
        }
        ContextEGL::ScopedMakeCurrent scopedCurrentContext = maybeContext.AcquireSuccess();
        ReleaseFrameTextures();
        MaybeError endErr = scopedCurrentContext.End();
        if (endErr.IsError()) {
            [[maybe_unused]] auto ignored = endErr.AcquireError();
        }
        return;
    }
    ReleaseFrameTextures();
}

void SwapChainEGL::ReleaseFrameTextures() {
    if (mTexture != nullptr) {
        mTexture->APIDestroy();
        mTexture = nullptr;
    }
    mTextureView = nullptr;
    // A failed Configure keeps this swapchain attached: never hand the destroyed frame out again.
    ForgetDestroyedCurrentTexture();

    for (Ref<Texture>& storage : mStorage) {
        if (storage != nullptr) {
            storage->APIDestroy();
            storage = nullptr;
        }
    }
}

void SwapChainEGL::AbandonFrameTexturesWithoutContext() {
    if (mTexture != nullptr) {
        mTexture->APIDestroy();
        mTexture = nullptr;
    }
    mTextureView = nullptr;
    ForgetDestroyedCurrentTexture();

    Device* device = ToBackend(GetDevice());
    for (Ref<Texture>& storage : mStorage) {
        if (storage != nullptr) {
            // Detach the GL handle before APIDestroy so immediate mode never retries a failing
            // MakeCurrent() inside IgnoreErrors(); defer deletion until a valid context binds.
            device->DeferDeleteTexture(storage->TakeOwnedTextureHandle());
            storage->APIDestroy();
            storage = nullptr;
        }
    }
}

MaybeError SwapChainEGL::CreateEGLSurface(const DisplayEGL* display) {
    DAWN_ASSERT(mEGLSurface == EGL_NO_SURFACE);

    EGLConfig config = display->ChooseWindowConfig(GetFormat(), &mWindowHasDepthStencil);
    if (config == kNoConfig) {
        return DAWN_FORMAT_INTERNAL_ERROR("Couldn't find an EGLConfig for %s on %s.", GetFormat(),
                                          GetSurface());
    }

    // [[maybe_unused]] to prevent unused variable warnings when platform code is disabled.
    [[maybe_unused]] const EGLFunctions& egl = display->egl.get();
    [[maybe_unused]] EGLDisplay eglDisplay = display->GetDisplay();
    Surface* surface = GetSurface();

    absl::InlinedVector<EGLint, 3> attribs;
    auto AddAttrib = [&](EGLint attrib, EGLint value) {
        attribs.push_back(attrib);
        attribs.push_back(value);
    };

    if (GetFormat() == wgpu::TextureFormat::RGBA8UnormSrgb) {
        DAWN_ASSERT(egl.HasExt(EGLExt::GLColorspace));
        AddAttrib(EGL_GL_COLORSPACE_KHR, EGL_GL_COLORSPACE_SRGB_KHR);
    }

    attribs.push_back(EGL_NONE);

    // Note that we cannot use ResultOrError<EGLSurface> as it might not have the required alignment
    // constraints.
    auto TryCreateSurface = [&]() -> MaybeError {
        switch (surface->GetType()) {
#if DAWN_PLATFORM_IS(ANDROID)
            case Surface::Type::AndroidWindow:
                mEGLSurface = egl.CreateWindowSurface(
                    eglDisplay, config,
                    static_cast<ANativeWindow*>(surface->GetAndroidNativeWindow()), attribs.data());
                return {};
#endif  // DAWN_PLATFORM_IS(ANDROID)
#if defined(DAWN_ENABLE_BACKEND_METAL)
            case Surface::Type::MetalLayer:
                mEGLSurface = egl.CreateWindowSurface(eglDisplay, config, surface->GetMetalLayer(),
                                                      attribs.data());
                return {};
#endif  // defined(DAWN_ENABLE_BACKEND_METAL)
#if DAWN_PLATFORM_IS(WIN32)
            case Surface::Type::WindowsHWND:
                mEGLSurface = egl.CreateWindowSurface(
                    eglDisplay, config, static_cast<HWND>(surface->GetHWND()), attribs.data());
                return {};
#endif  // DAWN_PLATFORM_IS(WIN32)
#if defined(DAWN_USE_X11)
            case Surface::Type::XlibWindow:
                mEGLSurface = egl.CreateWindowSurface(eglDisplay, config,
                                                      checked_cast<uint32_t>(surface->GetXWindow()),
                                                      attribs.data());
                return {};
#endif  // defined(DAWN_USE_X11)

            // TODO(344814083): Add support for creating surfaces using EGL_KHR_platform_base and
            // friends.
            case Surface::Type::WaylandSurface:

            default:
                return DAWN_FORMAT_INTERNAL_ERROR("%s cannot be supported on EGL.", surface);
        }
    };

    DAWN_TRY(TryCreateSurface());
    if (mEGLSurface == EGL_NO_SURFACE) {
        return DAWN_FORMAT_INTERNAL_ERROR("Couldn't create an EGLSurface for %s.", surface);
    }
    return {};
}

}  // namespace dawn::native::opengl
