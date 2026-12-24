#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#pragma comment(lib, "gdiplus.lib")

using namespace Gdiplus;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

namespace
{
    constexpr int kColumns = 8;
    constexpr int kRenderWidth = 172;
    constexpr int kRenderHeight = 192;
    constexpr float kIdleEnterSeconds = 4.0f;
    constexpr float kLieDownSeconds = 10.0f;
    constexpr float kSleepSeconds = 15.0f;
    constexpr float kRunCursorSpeed = 420.0f;
    constexpr float kWalkCursorSpeed = 35.0f;

    enum class Anim
    {
        Idle,
        Walk,
        Run,
        Sit,
        LieDown,
        Sleep,
        WakeUp
    };

    struct Frame
    {
        int width = 0;
        int height = 0;
        // BGRA, premultiplied alpha.
        std::vector<std::uint32_t> pixels;
    };

    struct Animation
    {
        std::vector<Frame> frames;
        float fps = 8.0f;
        bool loop = true;
    };

    struct SpriteSheet
    {
        static bool Load(const fs::path& path, int frameCount, Animation& out, float fps, bool loop)
        {
            Bitmap source(path.c_str());
            if (source.GetLastStatus() != Ok)
                return false;

            const int sheetW = static_cast<int>(source.GetWidth());
            const int sheetH = static_cast<int>(source.GetHeight());
            if (sheetW <= 0 || sheetH <= 0)
                return false;

            Bitmap normalized(sheetW, sheetH, PixelFormat32bppARGB);
            Graphics normalizeGraphics(&normalized);
            normalizeGraphics.SetCompositingMode(CompositingModeSourceCopy);
            normalizeGraphics.DrawImage(&source, 0, 0, sheetW, sheetH);

            Rect lockRect(0, 0, sheetW, sheetH);
            BitmapData data{};
            if (normalized.LockBits(&lockRect, ImageLockModeRead, PixelFormat32bppARGB, &data) != Ok)
                return false;

            const int rows = (frameCount + kColumns - 1) / kColumns;
            out.frames.clear();
            out.frames.reserve(frameCount);
            out.fps = fps;
            out.loop = loop;

            for (int index = 0; index < frameCount; ++index)
            {
                const int col = index % kColumns;
                const int row = index / kColumns;

                const int x0 = (col * sheetW) / kColumns;
                const int x1 = ((col + 1) * sheetW) / kColumns;
                const int y0 = (row * sheetH) / rows;
                const int y1 = ((row + 1) * sheetH) / rows;

                Frame frame;
                frame.width = x1 - x0;
                frame.height = y1 - y0;
                frame.pixels.resize(static_cast<size_t>(frame.width) * frame.height);

                for (int y = 0; y < frame.height; ++y)
                {
                    const auto* src = reinterpret_cast<const std::uint8_t*>(
                        static_cast<const std::uint8_t*>(data.Scan0) + (y0 + y) * data.Stride
                    ) + x0 * 4;

                    for (int x = 0; x < frame.width; ++x)
                    {
                        const std::uint8_t b = src[x * 4 + 0];
                        const std::uint8_t g = src[x * 4 + 1];
                        const std::uint8_t r = src[x * 4 + 2];
                        const std::uint8_t a = src[x * 4 + 3];

                        const auto premul = [a](std::uint8_t c) -> std::uint8_t
                        {
                            return static_cast<std::uint8_t>((static_cast<unsigned>(c) * a + 127) / 255);
                        };

                        frame.pixels[static_cast<size_t>(y) * frame.width + x] =
                            (static_cast<std::uint32_t>(a) << 24) |
                            (static_cast<std::uint32_t>(premul(r)) << 16) |
                            (static_cast<std::uint32_t>(premul(g)) << 8) |
                            static_cast<std::uint32_t>(premul(b));
                    }
                }
                out.frames.push_back(std::move(frame));
            }

            normalized.UnlockBits(&data);
            return !out.frames.empty();
        }
    };

    class AnimationController
    {
    public:
        void Add(Anim id, Animation animation)
        {
            m_animations.emplace(id, std::move(animation));
        }

        bool Has(Anim id) const
        {
            return m_animations.find(id) != m_animations.end();
        }

        void Play(Anim id, bool restart = false)
        {
            if (!Has(id))
                return;

            if (m_current != id || restart)
            {
                m_current = id;
                m_frame = 0;
                m_accumulator = 0.0f;
                m_finished = false;
            }
        }

        void Update(float dt)
        {
            auto it = m_animations.find(m_current);
            if (it == m_animations.end() || it->second.frames.empty() || m_finished)
                return;

            const Animation& anim = it->second;
            m_accumulator += dt;
            const float frameDuration = 1.0f / std::max(1.0f, anim.fps);

            while (m_accumulator >= frameDuration)
            {
                m_accumulator -= frameDuration;
                if (m_frame + 1 < static_cast<int>(anim.frames.size()))
                    ++m_frame;
                else if (anim.loop)
                    m_frame = 0;
                else
                    m_finished = true;
            }
        }

        const Frame* CurrentFrame() const
        {
            auto it = m_animations.find(m_current);
            if (it == m_animations.end() || it->second.frames.empty())
                return nullptr;

            const int index = std::clamp(m_frame, 0, static_cast<int>(it->second.frames.size()) - 1);
            return &it->second.frames[index];
        }

        bool Finished() const { return m_finished; }
        Anim Current() const { return m_current; }

    private:
        std::map<Anim, Animation> m_animations;
        Anim m_current = Anim::Idle;
        int m_frame = 0;
        float m_accumulator = 0.0f;
        bool m_finished = false;
    };

    class CatApp
    {
    public:
        bool Initialize(HINSTANCE instance)
        {
            m_instance = instance;

            GdiplusStartupInput gdiplusInput;
            if (GdiplusStartup(&m_gdiplusToken, &gdiplusInput, nullptr) != Ok)
                return false;

            const fs::path exeDir = GetExeDirectory();
            const fs::path assets = exeDir / L"assets";

            if (!LoadAnimation(assets / L"idle.png", 16, Anim::Idle, 8.0f, true) ||
                !LoadAnimation(assets / L"walk.png", 16, Anim::Walk, 12.0f, true) ||
                !LoadAnimation(assets / L"run.png", 12, Anim::Run, 16.0f, true) ||
                !LoadAnimation(assets / L"sit.png", 16, Anim::Sit, 8.0f, true) ||
                !LoadAnimation(assets / L"lie-down.png", 16, Anim::LieDown, 8.0f, true) ||
                !LoadAnimation(assets / L"sleep.png", 16, Anim::Sleep, 5.0f, true) ||
                !LoadAnimation(assets / L"wake-up.png", 16, Anim::WakeUp, 10.0f, false))
            {
                MessageBoxW(nullptr,
                    L"Не удалось загрузить спрайты. Проверьте наличие PNG в папке assets рядом с exe.",
                    L"Cat Companion", MB_ICONERROR | MB_OK);
                return false;
            }

            m_screenDC = GetDC(nullptr);
            m_memoryDC = CreateCompatibleDC(m_screenDC);

            BITMAPINFO bmi{};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = kRenderWidth;
            bmi.bmiHeader.biHeight = -kRenderHeight;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;

            m_dib = CreateDIBSection(m_memoryDC, &bmi, DIB_RGB_COLORS, &m_pixels, nullptr, 0);
            if (!m_dib || !m_pixels)
                return false;

            m_oldBitmap = static_cast<HBITMAP>(SelectObject(m_memoryDC, m_dib));

            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.hInstance = instance;
            wc.lpfnWndProc = WindowProc;
            wc.lpszClassName = L"CatCompanionWindow";
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            RegisterClassExW(&wc);

            m_hwnd = CreateWindowExW(
                WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                wc.lpszClassName,
                L"Cat Companion",
                WS_POPUP,
                0, 0, kRenderWidth, kRenderHeight,
                nullptr, nullptr, instance, this
            );

            if (!m_hwnd)
                return false;

            m_animation.Play(Anim::Idle);
            GetCursorPos(&m_cursor);
            m_catX = static_cast<float>(m_cursor.x - kRenderWidth - 20);
            m_catY = static_cast<float>(m_cursor.y - kRenderHeight / 2);
            m_lastCursor = m_cursor;
            m_lastCursorTime = Clock::now();
            m_lastMotionTime = m_lastCursorTime;
            m_lastUpdate = m_lastCursorTime;

            ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
            RenderAndPresent(false);
            return true;
        }

        int Run()
        {
            MSG msg{};
            while (m_running)
            {
                while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
                {
                    if (msg.message == WM_QUIT)
                    {
                        m_running = false;
                        break;
                    }
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }

                if (!m_running)
                    break;

                const auto now = Clock::now();
                float dt = std::chrono::duration<float>(now - m_lastUpdate).count();
                m_lastUpdate = now;
                dt = std::clamp(dt, 0.0f, 0.05f);

                Update(dt, now);
                RenderAndPresent(m_facingRight);
                Sleep(1);
            }
            return static_cast<int>(msg.wParam);
        }

        ~CatApp()
        {
            if (m_hwnd)
                DestroyWindow(m_hwnd);

            if (m_memoryDC)
            {
                if (m_oldBitmap)
                    SelectObject(m_memoryDC, m_oldBitmap);
                if (m_dib)
                    DeleteObject(m_dib);
                DeleteDC(m_memoryDC);
            }

            if (m_screenDC)
                ReleaseDC(nullptr, m_screenDC);

            if (m_gdiplusToken)
                GdiplusShutdown(m_gdiplusToken);
        }

    private:
        static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
        {
            CatApp* self = reinterpret_cast<CatApp*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (msg == WM_NCCREATE)
            {
                auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
                self = static_cast<CatApp*>(create->lpCreateParams);
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            }

            if (self && msg == WM_DESTROY)
                PostQuitMessage(0);

            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        static fs::path GetExeDirectory()
        {
            std::wstring path(32768, L'\0');
            const DWORD len = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
            path.resize(len);
            return fs::path(path).parent_path();
        }

        bool LoadAnimation(const fs::path& path, int frames, Anim id, float fps, bool loop)
        {
            Animation anim;
            if (!SpriteSheet::Load(path, frames, anim, fps, loop))
                return false;
            anim.fps = fps;
            anim.loop = loop;
            m_animation.Add(id, std::move(anim));
            return true;
        }

        void Update(float dt, Clock::time_point now)
        {
            POINT cursor{};
            GetCursorPos(&cursor);

            const float elapsed = std::max(0.001f,
                std::chrono::duration<float>(now - m_lastCursorTime).count());
            const float dx = static_cast<float>(cursor.x - m_lastCursor.x);
            const float dy = static_cast<float>(cursor.y - m_lastCursor.y);
            const float cursorSpeed = std::sqrt(dx * dx + dy * dy) / elapsed;
            m_lastCursorSpeed = cursorSpeed;

            if (cursorSpeed > kWalkCursorSpeed)
                m_lastMotionTime = now;

            m_lastCursor = cursor;
            m_lastCursorTime = now;

            const float idleSeconds =
                std::chrono::duration<float>(now - m_lastMotionTime).count();

            if (cursorSpeed > kWalkCursorSpeed)
            {
                m_isFollowing = true;
                m_facingRight = dx >= 0.0f;

                if (m_animation.Current() == Anim::Sleep ||
                    m_animation.Current() == Anim::LieDown ||
                    m_animation.Current() == Anim::Sit)
                {
                    m_animation.Play(Anim::WakeUp, true);
                }
                else if (m_animation.Current() == Anim::WakeUp)
                {
                    // Finish wake-up before switching to locomotion.
                }
                else
                {
                    m_animation.Play(cursorSpeed >= kRunCursorSpeed ? Anim::Run : Anim::Walk);
                }
            }
            else
            {
                m_isFollowing = false;

                if (m_animation.Current() == Anim::WakeUp && !m_animation.Finished())
                {
                    // Let the wake-up animation finish.
                }
                else if (idleSeconds >= kSleepSeconds)
                    m_animation.Play(Anim::Sleep);
                else if (idleSeconds >= kLieDownSeconds)
                    m_animation.Play(Anim::LieDown);
                else if (idleSeconds >= kIdleEnterSeconds)
                    m_animation.Play(Anim::Sit);
                else
                    m_animation.Play(Anim::Idle);
            }

            if (m_isFollowing)
            {
                const float offsetX = m_facingRight
                    ? -static_cast<float>(kRenderWidth) - 12.0f
                    : 12.0f;

                const float targetX = static_cast<float>(cursor.x) + offsetX;
                const float targetY = static_cast<float>(cursor.y) - kRenderHeight * 0.55f;

                const float alpha = 1.0f - std::exp(-7.0f * dt);
                m_catX += (targetX - m_catX) * alpha;
                m_catY += (targetY - m_catY) * alpha;
            }
            else
            {
                // A tiny settling movement keeps the pet from looking mechanically frozen.
                const float targetY = static_cast<float>(cursor.y) - kRenderHeight * 0.55f;
                const float alpha = 1.0f - std::exp(-1.5f * dt);
                m_catY += (targetY - m_catY) * alpha;
            }

            m_animation.Update(dt);

            if (m_animation.Current() == Anim::WakeUp && m_animation.Finished())
            {
                if (m_isFollowing)
                    m_animation.Play(m_lastCursorSpeed >= kRunCursorSpeed ? Anim::Run : Anim::Walk);
                else if (idleSeconds >= kSleepSeconds)
                    m_animation.Play(Anim::Sleep);
                else if (idleSeconds >= kLieDownSeconds)
                    m_animation.Play(Anim::LieDown);
                else if (idleSeconds >= kIdleEnterSeconds)
                    m_animation.Play(Anim::Sit);
                else
                    m_animation.Play(Anim::Idle);
            }
        }

        static std::uint8_t Channel(std::uint32_t pixel, int shift)
        {
            return static_cast<std::uint8_t>((pixel >> shift) & 0xFF);
        }

        void RenderAndPresent(bool flip)
        {
            const Frame* frame = m_animation.CurrentFrame();
            if (!frame || !m_pixels)
                return;

            auto* dst = static_cast<std::uint32_t*>(m_pixels);
            std::fill(dst, dst + (kRenderWidth * kRenderHeight), 0u);

            for (int y = 0; y < kRenderHeight; ++y)
            {
                const float sy = ((y + 0.5f) * frame->height / kRenderHeight) - 0.5f;
                const int y0 = std::clamp(static_cast<int>(std::floor(sy)), 0, frame->height - 1);
                const int y1 = std::min(y0 + 1, frame->height - 1);
                const float fy = std::clamp(sy - std::floor(sy), 0.0f, 1.0f);

                for (int x = 0; x < kRenderWidth; ++x)
                {
                    const float normalizedX = (x + 0.5f) / kRenderWidth;
                    const float sx = (flip ? (1.0f - normalizedX) : normalizedX) * frame->width - 0.5f;
                    const int x0 = std::clamp(static_cast<int>(std::floor(sx)), 0, frame->width - 1);
                    const int x1 = std::min(x0 + 1, frame->width - 1);
                    const float fx = std::clamp(sx - std::floor(sx), 0.0f, 1.0f);

                    const std::uint32_t p00 = frame->pixels[static_cast<size_t>(y0) * frame->width + x0];
                    const std::uint32_t p10 = frame->pixels[static_cast<size_t>(y0) * frame->width + x1];
                    const std::uint32_t p01 = frame->pixels[static_cast<size_t>(y1) * frame->width + x0];
                    const std::uint32_t p11 = frame->pixels[static_cast<size_t>(y1) * frame->width + x1];

                    std::uint32_t result = 0;
                    for (int shift : {0, 8, 16, 24})
                    {
                        const float top = Channel(p00, shift) * (1.0f - fx) + Channel(p10, shift) * fx;
                        const float bottom = Channel(p01, shift) * (1.0f - fx) + Channel(p11, shift) * fx;
                        const auto value = static_cast<std::uint32_t>(
                            std::clamp(top * (1.0f - fy) + bottom * fy, 0.0f, 255.0f) + 0.5f);
                        result |= value << shift;
                    }
                    dst[static_cast<size_t>(y) * kRenderWidth + x] = result;
                }
            }

            POINT destination{
                static_cast<LONG>(std::lround(m_catX)),
                static_cast<LONG>(std::lround(m_catY))
            };
            SIZE size{ kRenderWidth, kRenderHeight };
            POINT source{ 0, 0 };
            BLENDFUNCTION blend{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };

            UpdateLayeredWindow(
                m_hwnd, m_screenDC, &destination, &size,
                m_memoryDC, &source, 0, &blend, ULW_ALPHA
            );
        }

        HINSTANCE m_instance = nullptr;
        HWND m_hwnd = nullptr;
        ULONG_PTR m_gdiplusToken = 0;

        HDC m_screenDC = nullptr;
        HDC m_memoryDC = nullptr;
        HBITMAP m_dib = nullptr;
        HBITMAP m_oldBitmap = nullptr;
        void* m_pixels = nullptr;

        AnimationController m_animation;
        POINT m_cursor{};
        POINT m_lastCursor{};
        Clock::time_point m_lastCursorTime{};
        Clock::time_point m_lastMotionTime{};
        Clock::time_point m_lastUpdate{};

        float m_catX = 0.0f;
        float m_catY = 0.0f;
        float m_lastCursorSpeed = 0.0f;
        bool m_facingRight = true;
        bool m_isFollowing = false;
        bool m_running = true;
    };
}

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int)
{
    CatApp app;
    if (!app.Initialize(instance))
        return 1;

    return app.Run();
}
