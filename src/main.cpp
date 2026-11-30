#include <SKSE/SKSE.h>
#include <RE/Skyrim.h>
#include "MagelightUI_Mod.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <thread>

namespace {
    constexpr const char* kModId = "GoW2018HUD";
    constexpr const char* kModName = "Modern Skyrim - Secunda HUD";
    constexpr int kTargetW = 560;
    constexpr int kTargetH = 84;
    constexpr int kTargetY = 36;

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
        return std::max(1.0f, base + mod);
    }

    float GetCurAV(RE::Actor* a, RE::ActorValue av) {
        if (!a) return 0.0f;
        auto* owner = a->AsActorValueOwner();
        return owner ? std::max(0.0f, owner->GetActorValue(av)) : 0.0f;
    }

    std::string TargetPagePath() {
        auto p = std::filesystem::path(SKSE::GetPluginPath()) / ".." / ".." / "Data" / "Magelight" / kModId / "views" / "target" / "index.html";
        auto u = p.u8string();
        return std::string(reinterpret_cast<const char*>(u.data()), u.size());
    }

    void EnsureViews() {
        if (!g_mod.v4()) return;
        if (!g_hudView) {
            g_mod.v4()->FindView(kModId, "hud", &g_hudView);
        }
        if (!g_targetView) {
            if (!g_mod.v4()->FindView(kModId, "target", &g_targetView)) {
                int x = 680;
                if (auto* renderer = RE::BSGraphics::Renderer::GetSingleton()) {
                    auto size = renderer->GetScreenSize();
                    if (size.width > static_cast<std::uint32_t>(kTargetW)) {
                        x = static_cast<int>((size.width - kTargetW) / 2);
                    }
                }
                MAGELIGHT_API::ViewOptions opts{};
                opts.x = x;
                opts.y = kTargetY;
                opts.w = kTargetW;
                opts.h = kTargetH;
                opts.anchor = MAGELIGHT_API::Anchor::TopLeft;
                opts.clickThrough = true;
                opts.startVisible = true;
                const auto page = TargetPagePath();
                g_targetView = g_mod.createView("target", page.c_str(), MAGELIGHT_API::Layer::HUD, opts);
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

    void OnMessage(SKSE::MessagingInterface::Message* msg) {
        if (msg->type != SKSE::MessagingInterface::kDataLoaded) return;

        if (!g_mod.acquire(kModId, kModName, 0, 16, 0)) {
            SKSE::log::warn("SecundaHUD: Magelight UI not found.");
            return;
        }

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

SKSEPluginLoad(const SKSE::LoadInterface* skse) {
    SKSE::Init(skse);
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    return true;
}
