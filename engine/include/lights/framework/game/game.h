//
// Created by ozzadar on 2024-12-18.
//

#pragma once

#include <memory>
#include <toml.hpp>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#include "lights/core/audio/audio_subsystem.h"
#include "lights/core/platform/window.h"
#include "lights/core/rendering/renderer.h"
#include "lights/core/util/configuration.h"
#include "lights/framework/input/input_subsystem.h"
#include "lights/framework/scene/scene.h"
#include <lights/core/util/profiling.h>

namespace OZZ::game {
    enum class EWindowMode { Windowed, BorderlessFullscreen };

    struct GameParameters {
        // Engine header
        float FPS{120.f};

        //  Window header
        EWindowMode WindowMode{EWindowMode::Windowed};
        glm::ivec2 WindowSize{1280, 720}; // Only used in Windowed mode

        uint32_t SampleRate{44100};
        uint8_t AudioChannels{2};

        bool fromToml(toml::basic_value<toml::type_config> data) {
            try {
                if (const auto EngineSection = data.at("Engine"); data.contains("Engine") && EngineSection.is_table()) {
                    if (EngineSection.contains("FPS") && EngineSection.at("FPS").is_floating()) {
                        FPS = static_cast<float>(EngineSection.at("FPS").as_floating());
                    }
                }

                if (const auto WindowSection = data.at("Window"); WindowSection.is_table()) {
                    if (WindowSection.contains("Mode") && WindowSection.at("Mode").is_integer()) {
                        WindowMode = static_cast<EWindowMode>(WindowSection.at("Mode").as_integer());
                    }
                    if (WindowSection.contains("Size") && WindowSection.at("Size").is_array()) {
                        const auto& sizeArray = WindowSection.at("Size");
                        if (sizeArray.size() == 2 && sizeArray[0].is_integer() && sizeArray[1].is_integer()) {
                            WindowSize.x = static_cast<int>(sizeArray[0].as_integer());
                            WindowSize.y = static_cast<int>(sizeArray[1].as_integer());
                        }
                    }
                }

                if (data.contains("Audio")) {
                    const auto AudioSection = data.at("Audio");
                    if (AudioSection.contains("SampleRate") && AudioSection.at("SampleRate").is_integer()) {
                        SampleRate = static_cast<uint32_t>(AudioSection.at("SampleRate").as_integer());
                    }
                    if (AudioSection.contains("Channels") && AudioSection.at("Channels").is_integer()) {
                        AudioChannels = static_cast<uint8_t>(AudioSection.at("Channels").as_integer());
                    }
                }
            } catch (...) {
                return false;
            }
            return true;
        }

        [[nodiscard]] toml::basic_value<toml::type_config> toToml() const {
            toml::basic_value<toml::type_config> value;
            value["Engine"]["FPS"] = FPS;
            value["Window"]["Mode"] = static_cast<int>(WindowMode);
            value["Window"]["Size"] = std::vector<int>{WindowSize.x, WindowSize.y};
            value["Audio"]["SampleRate"] = SampleRate;
            value["Audio"]["Channels"] = AudioChannels;
            return value;
        }
    };

    template <typename SceneType>
    class LightsGame {
    public:
        explicit LightsGame(const std::filesystem::path& configFilePath,
                            rendering::RHIBackend preferredBackend = rendering::RHIBackend::Auto)
            : params(Configuration<GameParameters>(configFilePath))
            // Resolve Auto to a concrete backend exactly once, up front, so the window
            // and the RHI device always agree on which backend is in use.
            , resolvedBackend(rendering::ResolveBackend(preferredBackend)) {}

        ~LightsGame() {
            scene.reset();
            renderer.reset();
            window.reset();
            input.reset();
        }

        void Run() {
            bRunning = true;

            initInput();
            initWindow();
            initAudio();
            initViewport();
            initRenderer();
            updateViewport(window->GetSize()); // initialize viewport to correct window size
            initScene();
            window->Show();
            resetSleepStatistics();

            lastTickTime = std::chrono::high_resolution_clock::now();
            lastRenderTime = lastTickTime;
            renderRate = std::chrono::duration<float>(1.0f / params.Config.FPS);

#ifdef __EMSCRIPTEN__
            // The browser owns the event loop; a blocking while-loop would freeze
            // the page. Hand control to Emscripten, which drives one frame per
            // requestAnimationFrame callback (fps = 0). simulate_infinite_loop = 1
            // unwinds the C++ stack immediately after this call returns.
            emscripten_set_main_loop_arg(&LightsGame::emscriptenFrame, this, 0, 1);
#else
            while (bRunning) {
                tickFrame();
            }
#endif
        }

    private:
        // One iteration of the game loop. On desktop it is called in a tight
        // while-loop; on web it is invoked once per browser animation frame.
        void tickFrame() {
            OZZ_PROFILE_SCOPE_N("GameLoop");
            if (scene->HasSceneEnded()) {
                stopLoop();
                return;
            }

            window->PollEvents();
            if (!bRunning) {
                stopLoop();
                return;
            }

            // Tick on all polled events
            if (input) {
                input->Tick(window->GetKeyStates(), window->GetControllerState(), window->GetMouseButtonStates());
            }

            auto currentTime = std::chrono::high_resolution_clock::now();
            resourceManager->Tick();
            {
                // Tick and render all scenes
                auto deltaTime = std::chrono::duration<float>(currentTime - lastTickTime).count();

                // in situations where the tick gets artificially slowed (Steamdeck pause, window move / resize), we
                // don't want to have a ridiculous DeltaTime gap.
                if (deltaTime > 1.f) {
                    deltaTime = 0.f;
                }

                scene->Tick(deltaTime);

                if (currentTime - lastRenderTime >= renderRate) {
                    drawScene(scene.get());
                    lastRenderTime = currentTime;
                }
                lastTickTime = currentTime;
            }

#ifndef __EMSCRIPTEN__
            // The browser paces frames via requestAnimationFrame; a busy sleep
            // would only burn the main thread. Only the desktop path throttles.
            auto frameTime = std::chrono::high_resolution_clock::now();
            const double sleepsSec = 1.0 / params.Config.FPS - (frameTime - currentTime).count() / 1e9;
            preciseSleep(sleepsSec);
#endif
            OZZ_FRAME_MARK;
        }

        // Tear down the loop in a way that is correct on both platforms.
        void stopLoop() {
            bRunning = false;
#ifdef __EMSCRIPTEN__
            emscripten_cancel_main_loop();
#endif
        }

#ifdef __EMSCRIPTEN__
        static void emscriptenFrame(void* arg) {
            static_cast<LightsGame*>(arg)->tickFrame();
        }
#endif

        void initWindow() {
            OZZ::platform::WindowCallbacks callbacks{.OnWindowClose =
                                                         [this]() {
                                                             if (!scene || scene->AllowWindowClose())
                                                                 bRunning = false;
                                                         },
                                                     .OnWindowResized =
                                                         [this](glm::ivec2 size) {
                                                             updateViewport(size);
                                                             if (scene) {
                                                                 scene->WindowResized(size);
                                                                 drawScene(scene.get());
                                                             }
                                                         },
                                                     .OnKeyPressed =
                                                         [this](InputKey key, EKeyState state) {
                                                             input->NotifyInputEvent({key, state});
                                                         },
                                                     .OnTextEvent =
                                                         [this](unsigned int unicode) {
                                                             // one byte of UTF-8 text per call (see the SDL window)
                                                             char character = static_cast<char>(unicode);
                                                             input->NotifyTextEvent(character);
                                                         },
                                                     .OnMouseMove =
                                                         [this](const glm::vec2 pos) {
                                                             input->NotifyMouseMove(pos);
                                                         },
                                                     .OnMouseScroll =
                                                         [this](const glm::vec2 delta) {
                                                             input->NotifyMouseScroll(delta);
                                                         }};
            window = std::make_shared<Window>(std::move(callbacks), resolvedBackend);
            input->SetTextModeFunc([this](bool bIsTextMode) {
                window->SetTextMode(bIsTextMode);
            });
            input->SetClipboardFuncs(
                [this] {
                    return window->GetClipboardText();
                },
                [this](const std::string& text) {
                    window->SetClipboardText(text);
                });

            if (params.Config.WindowMode == EWindowMode::BorderlessFullscreen) {
                window->SetFullscreen(true);
            } else {
                window->SetFullscreen(false);
                window->SetWindowedSize(params.Config.WindowSize);
            }
        }

        void initAudio() {
            audio = std::make_shared<lights::audio::AudioSubsystem>();
            audio->Init();
        }

        void initViewport() {
            // set up the viewport
            const auto size = window->GetSize();
            updateViewport(size);
        }

        void initInput() { input = std::make_shared<InputSubsystem>(); }

        void initRenderer() {
            renderer = std::make_unique<Renderer>();
            renderer->Init({
                .AppName = "Ozzadar Game",
                .AppVersion = {0, 1, 0, 0},
                .EngineName = "Ozzadar Engine",
                .EngineVersion = {0, 1, 0, 0},
                .RequiredInstanceExtensions = window->GetRequiredInstanceExtensions(),
                .GetWindowFramebufferSizeFunction =
                    [this]() {
                        return std::make_pair(window->GetSize().x, window->GetSize().y);
                    },
                .CreateSurfaceFunction =
                    [this](void* instance, void* surface) {
                        return window->CreateSurface(instance, surface);
                    },
                .GetNativeWindowHandlesFunction =
                    [this]() {
                        return window->GetNativeWindowHandles();
                    },
            }, resolvedBackend);

            resourceManager = std::make_unique<scene::ResourceManager>(renderer->GetDevice());
        }

        void initScene() {
            scene = std::make_unique<SceneType>();
            scene->InitScene(renderer->GetDevice(), input, resourceManager.get());
            scene->WindowResized(window->GetSize());
        }

        // TODO: The viewport will probably live in a render target
        void updateViewport(glm::uvec2 size) {
            // TODO: GOTTA REIMPLEMENT THIS
            if (renderer) {
                renderer->ViewportResize(size);
            }
        }

        void drawScene(OZZ::scene::Scene* scene) {
            OZZ_PROFILE_FUNCTION;
            renderer->ExecuteSceneGraph(scene->GetSceneGraph());
        }

        void preciseSleep(double seconds) {
            // ref: https://blat-blatnik.github.io/computerBear/making-accurate-sleep-function/
            using namespace std;
            using namespace std::chrono;

            while (seconds > sleepEstimate) {
                auto start = high_resolution_clock::now();
                this_thread::sleep_for(milliseconds(1));
                auto end = high_resolution_clock::now();

                double observed = (end - start).count() / 1e9;
                seconds -= observed;

                ++sleepCount;
                const double delta = observed - sleepMean;
                sleepMean += delta / static_cast<double>(sleepCount);
                sleepM2 += delta * (observed - sleepMean);
                const double stddev = sqrt(sleepM2 / static_cast<double>(sleepCount - 1));
                sleepEstimate = sleepMean + stddev;
            }

            // spin lock
            const auto start = high_resolution_clock::now();
            while ((high_resolution_clock::now() - start).count() / 1e9 < seconds) {
            }
        }

        void resetSleepStatistics() {
            sleepEstimate = 5e-3;
            sleepMean = 5e-3;
            sleepM2 = 0.0;
            sleepCount = 1;
        }

    private:
        bool bRunning{false};
        OZZ::Configuration<GameParameters> params;
        // Concrete backend (never Auto) — resolved once in the constructor.
        rendering::RHIBackend resolvedBackend;

        std::shared_ptr<Window> window{nullptr};
        std::shared_ptr<InputSubsystem> input{nullptr};
        std::shared_ptr<lights::audio::AudioSubsystem> audio{nullptr};

        std::unique_ptr<OZZ::scene::Scene> scene{nullptr};
        std::unique_ptr<Renderer> renderer{nullptr};

        std::unique_ptr<scene::ResourceManager> resourceManager{nullptr};

        double sleepEstimate {5e-3};
        double sleepMean {5e-3};
        double sleepM2 {0.0};
        int64_t sleepCount {1};

        // Frame-loop timing. Members (not locals) so the per-frame step can be
        // driven either by the desktop while-loop or by Emscripten's callback.
        std::chrono::high_resolution_clock::time_point lastTickTime{};
        std::chrono::high_resolution_clock::time_point lastRenderTime{};
        std::chrono::duration<float> renderRate{};
    };
} // namespace OZZ::game
