#include <SKSE/SKSE.h>
#include <RE/Skyrim.h>
#include <spdlog/sinks/basic_file_sink.h>
#include "MagelightUI_Mod.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <thread>

namespace {
    constexpr const char* kModId = "GoW2018HUD";
    constexpr const char* kModName = "Modern Skyrim - Secunda HUD";

    MAGELIGHT_API::MagelightMod g_mod;
    MAGELIGHT_API::ViewId g_hudView = 0;
    MAGELIGHT_API::ViewId g_targetView = 0;

    std::atomic<bool> g_running{ false };
    std::jthread g_ticker;

    struct PlayerCache {
        int hp = -1, hpMax = -1;
        int sp = -1, spMax = -1;
        int mp = -1, mpMax = -1;
    } g_playerCache;

    struct TargetCache {
        bool visible = false;
        RE::FormID formId = 0;
        int hp = -1, hpMax = -1;
        bool hostile = true;
    } g_targetCache;

    RE::ActorHandle g_lastTarget;
    std::chrono::steady_clock::time_point g_lastTargetSeen{};

    std::string EscapeJson(const char* s) {
        if (!s) return "";
        std::string out;
        for (; *s; ++s) {
            if (*s == '"' || *s == '\\') out.push_back('\\');
            out.push_back(*s);
        }
        return out;
    }

    float GetMaxAV(RE::Actor* a, RE::ActorValue av) {
        if (!a) return 100.0f;
        auto* owner = a->AsActorValueOwner();
        if (!owner) return 100.0f;
        float base = owner->GetPermanentActorValue(av);
        float mod = a->GetActorValueModifier(RE::ACTOR_VALUE_MODIFIER::kTemporary, av);
        return (std::max)(1.0f, base + mod);
    }

    float GetCurAV(RE::Actor* a, RE::ActorValue av) {
        if (!a) return 0.0f;
        auto* owner = a->AsActorValueOwner();
        return owner ? (std::max)(0.0f, owner->GetActorValue(av)) : 0.0f;
    }

    void EnsureViews() {
        if (!g_mod.v4()) return;
        if (!g_hudView) {
            g_mod.v4()->FindView(g_mod.id(), "hud", &g_hudView);
            if (g_hudView) {
                SKSE::log::info("SecundaHUD: Found 'hud' view ({})", g_hudView);
                g_playerCache = {};
            }
        }
        if (!g_targetView) {
            g_mod.v4()->FindView(g_mod.id(), "target", &g_targetView);
            if (g_targetView) {
                SKSE::log::info("SecundaHUD: Found 'target' view ({})", g_targetView);
                g_targetCache = {};
            }
        }
    }

    void UpdateOnGameThread() {
        auto* ui = RE::UI::GetSingleton();
        if (!ui || ui->GameIsPaused() || ui->IsMenuOpen(RE::MainMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
            return;
        }

        EnsureViews();
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player || !g_mod.v4()) return;

        // 1. Player Vitals
        if (g_hudView) {
            float hp = GetCurAV(player, RE::ActorValue::kHealth);
            float hpMax = GetMaxAV(player, RE::ActorValue::kHealth);
            float sp = GetCurAV(player, RE::ActorValue::kStamina);
            float spMax = GetMaxAV(player, RE::ActorValue::kStamina);
            float mp = GetCurAV(player, RE::ActorValue::kMagicka);
            float mpMax = GetMaxAV(player, RE::ActorValue::kMagicka);

            int iHp = static_cast<int>(std::lround(hp));
            int iHpMax = static_cast<int>(std::lround(hpMax));
            int iSp = static_cast<int>(std::lround(sp));
            int iSpMax = static_cast<int>(std::lround(spMax));
            int iMp = static_cast<int>(std::lround(mp));
            int iMpMax = static_cast<int>(std::lround(mpMax));

            if (iHp != g_playerCache.hp || iHpMax != g_playerCache.hpMax ||
                iSp != g_playerCache.sp || iSpMax != g_playerCache.spMax ||
                iMp != g_playerCache.mp || iMpMax != g_playerCache.mpMax) {
                g_playerCache = { iHp, iHpMax, iSp, iSpMax, iMp, iMpMax };
                char js[320];
                std::snprintf(js, sizeof(js),
                    "window.updateVitals({hp:%d,hpMax:%d,hpPct:%.4f,sp:%d,spMax:%d,spPct:%.4f,mp:%d,mpMax:%d,mpPct:%.4f});",
                    iHp, iHpMax, hp / hpMax,
                    iSp, iSpMax, sp / spMax,
                    iMp, iMpMax, mp / mpMax);
                g_mod.v4()->InvokeJS(g_hudView, js);
            }
        }

        // 2. Top-Center Target / Enemy Bar
        if (g_targetView) {
            RE::Actor* target = nullptr;
            if (auto* cross = RE::CrosshairPickData::GetSingleton()) {
                if (auto ref = cross->targetActor.get()) {
                    if (auto* act = ref->As<RE::Actor>(); act && !act->IsDead()) {
                        target = act;
                    }
                }
            }
            if (!target) {
                if (auto ref = player->GetActorRuntimeData().currentCombatTarget.get()) {
                    if (auto* act = ref.get(); act && !act->IsDead()) {
                        target = act;
                    }
                }
            }

            const auto now = std::chrono::steady_clock::now();
            if (target) {
                g_lastTarget = target->CreateRefHandle();
                g_lastTargetSeen = now;
            } else if (auto last = g_lastTarget.get(); last && !last->IsDead() && (now - g_lastTargetSeen) < std::chrono::milliseconds(2500)) {
                target = last.get();
            }

            if (!target) {
                if (g_targetCache.visible) {
                    g_targetCache.visible = false;
                    g_targetCache.formId = 0;
                    g_mod.v4()->InvokeJS(g_targetView, "window.updateTarget({visible:false});");
                }
            } else {
                float thp = GetCurAV(target, RE::ActorValue::kHealth);
                float thpMax = GetMaxAV(target, RE::ActorValue::kHealth);
                int iThp = static_cast<int>(std::lround(thp));
                int iThpMax = static_cast<int>(std::lround(thpMax));
                bool hostile = target->IsHostileToActor(player);
                auto fid = target->GetFormID();

                if (!g_targetCache.visible || fid != g_targetCache.formId ||
                    iThp != g_targetCache.hp || iThpMax != g_targetCache.hpMax ||
                    hostile != g_targetCache.hostile) {
                    g_targetCache = { true, fid, iThp, iThpMax, hostile };
                    std::string safeName = EscapeJson(target->GetDisplayFullName());
                    int lvl = target->GetLevel();
                    char js[512];
                    std::snprintf(js, sizeof(js),
                        "window.updateTarget({visible:true,name:\"%s\",level:%d,hp:%d,hpMax:%d,hpPct:%.4f,hostile:%s});",
                        safeName.c_str(), lvl, iThp, iThpMax, thp / thpMax, hostile ? "true" : "false");
                    g_mod.v4()->InvokeJS(g_targetView, js);
                }
            }
        }
    }

    void SetupLogging() {
        auto path = SKSE::log::log_directory();
        if (!path) return;
        *path /= "SecundaHUD.log";
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
        auto log = std::make_shared<spdlog::logger>("global log", std::move(sink));
        log->set_level(spdlog::level::info);
        log->flush_on(spdlog::level::info);
        spdlog::set_default_logger(std::move(log));
    }

    void OnMessage(SKSE::MessagingInterface::Message* msg) {
        if (msg->type == SKSE::MessagingInterface::kPostLoadGame || msg->type == SKSE::MessagingInterface::kNewGame) {
            g_playerCache = {};
            g_targetCache = {};
            return;
        }
        if (msg->type != SKSE::MessagingInterface::kDataLoaded) return;

        if (!g_mod.acquire(kModId, kModName, 0, 16, 0)) {
            SKSE::log::warn("SecundaHUD: Magelight UI not found.");
            return;
        }

        SKSE::log::info("SecundaHUD: Acquired Magelight UI (modId={})", kModId);
        EnsureViews();

        if (!g_running.exchange(true)) {
            g_ticker = std::jthread([](std::stop_token st) {
                while (!st.stop_requested() && g_running.load()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(33));
                    if (auto* tasks = SKSE::GetTaskInterface()) {
                        tasks->AddTask([]() { UpdateOnGameThread(); });
                    }
                }
            });
        }
    }
}

SKSEPluginInfo(
    .Version = { 1, 0, 0, 0 },
    .Name = "SecundaHUD",
    .Author = "Custom",
    .SupportEmail = "",
    .StructCompatibility = SKSE::StructCompatibility::Independent,
    .RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary
)

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SetupLogging();
    SKSE::Init(skse);
    SKSE::log::info("SecundaHUD loaded.");
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    return true;
}
