#include "DeckMenu.h"

#include <Windows.h>
#include <Psapi.h>

#include <cmath>
#include <cstring>
#include <cfloat>
#include <algorithm>
#include <unordered_set>
#include <iterator>

#include <IconsMaterialDesign.h>

#include <Glacier/ZGameLoopManager.h>
#include <Glacier/ZGameTime.h>
#include <Glacier/ZInput.h>
#include <Glacier/ZInputActionManager.h>
#include <Glacier/ZHitman5.h>
#include <Glacier/ZActor.h>
#include <Glacier/ZHM5BaseCharacter.h>
#include <Glacier/ZCameraEntity.h>
#include <Glacier/ZApplicationEngineWin32.h>
#include <Glacier/ZEngineAppCommon.h>
#include <Glacier/ZFreeCamera.h>
#include <Glacier/ZRender.h>
#include <Glacier/ZCollision.h>
#include <Glacier/ZPhysics.h>
#include <Glacier/ZPathfinder.h>
#include <Glacier/ZGeomEntity.h>
#include <Glacier/ZEvergreenCampaignManager.h>
#include <Glacier/ZScene.h>
#include <Glacier/ZOnlineManager.h>
#include <random>
#include <queue>
#include <functional>
#include <Glacier/ZSpatialEntity.h>
#include <Glacier/ZAction.h>
#include <Glacier/ZHM5CrippleBox.h>
#include <Glacier/ZModule.h>
#include <Glacier/ZItem.h>
#include <Glacier/SExternalReferences.h>
#include <Glacier/ZInventory.h>
#include <Glacier/ZRepository.h>
#include <Glacier/ZObject.h>
#include <Glacier/ZContentKitManager.h>
#include <Glacier/ZOutfit.h>

#undef min
#undef max

namespace {
    // ---- Controller blocking -------------------------------------------------------------
    // While the menu is open the game must not see the controller at all (no moving, no
    // weapon wheel, no dropping items, no UI). The game reads the pad through XInput, so we
    // patch its XInputGetState import to hand it an idle controller. Deck Menu itself calls the
    // real function directly, so it still sees every button.
    std::atomic<bool> g_BlockPad = false;
    std::atomic<bool> g_MaskLT = false;    // forge mode: LT belongs to Deck Menu, not "aim"
    std::atomic<bool> g_MaskDpad = false;  // forge mode while holding: D-pad moves/rotates the object

    using XInputGetStateRaw = DWORD(WINAPI*)(DWORD, void*);
    XInputGetStateRaw g_RealGetState = nullptr;
    XInputGetStateRaw g_RealGetStateEx = nullptr;

    struct SRawPadState {
        DWORD PacketNumber;
        WORD Buttons;
        BYTE LeftTrigger;
        BYTE RightTrigger;
        BYTE Rest[8];
    };

    void MaskState(void* p_State) {
        auto* s_State = static_cast<SRawPadState*>(p_State);

        if (g_MaskLT.load(std::memory_order_relaxed))
            s_State->LeftTrigger = 0;

        if (g_MaskDpad.load(std::memory_order_relaxed))
            s_State->Buttons &= ~0x000F;
    }

    void BlankState(void* p_State) {
        auto* s_State = static_cast<SRawPadState*>(p_State);
        const DWORD s_Packet = s_State->PacketNumber;
        memset(s_State, 0, sizeof(SRawPadState));
        s_State->PacketNumber = s_Packet;
    }

    DWORD WINAPI HookedGetState(DWORD p_Index, void* p_State) {
        const DWORD s_Result = g_RealGetState ? g_RealGetState(p_Index, p_State) : ERROR_DEVICE_NOT_CONNECTED;

        if (s_Result == ERROR_SUCCESS && g_BlockPad.load(std::memory_order_relaxed))
            BlankState(p_State);
        else if (s_Result == ERROR_SUCCESS)
            MaskState(p_State);

        return s_Result;
    }

    DWORD WINAPI HookedGetStateEx(DWORD p_Index, void* p_State) {
        const DWORD s_Result = g_RealGetStateEx ? g_RealGetStateEx(p_Index, p_State) : ERROR_DEVICE_NOT_CONNECTED;

        if (s_Result == ERROR_SUCCESS && g_BlockPad.load(std::memory_order_relaxed))
            BlankState(p_State);
        else if (s_Result == ERROR_SUCCESS)
            MaskState(p_State);

        return s_Result;
    }

    bool PatchSlot(void** p_Slot, void* p_New) {
        DWORD s_Old;

        if (!VirtualProtect(p_Slot, sizeof(void*), PAGE_READWRITE, &s_Old))
            return false;

        *p_Slot = p_New;
        VirtualProtect(p_Slot, sizeof(void*), s_Old, &s_Old);
        return true;
    }

    // Patch every module's XInput imports (the game exe and anything else that reads the pad).
    int PatchXInputImports(HMODULE p_Self) {
        HMODULE s_Modules[1024];
        DWORD s_Needed = 0;
        int s_Patched = 0;

        if (!EnumProcessModules(GetCurrentProcess(), s_Modules, sizeof(s_Modules), &s_Needed))
            return 0;

        const size_t s_Count = std::min<size_t>(s_Needed / sizeof(HMODULE), std::size(s_Modules));

        for (size_t m = 0; m < s_Count; ++m) {
            const HMODULE s_Module = s_Modules[m];

            if (s_Module == p_Self)
                continue;

            auto* s_Base = reinterpret_cast<uint8_t*>(s_Module);
            auto* s_Dos = reinterpret_cast<IMAGE_DOS_HEADER*>(s_Base);

            if (s_Dos->e_magic != IMAGE_DOS_SIGNATURE)
                continue;

            auto* s_Nt = reinterpret_cast<IMAGE_NT_HEADERS*>(s_Base + s_Dos->e_lfanew);
            const auto& s_Dir = s_Nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];

            if (!s_Dir.VirtualAddress)
                continue;

            for (auto* s_Imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(s_Base + s_Dir.VirtualAddress);
                 s_Imp->Name; ++s_Imp) {
                const char* s_DllName = reinterpret_cast<const char*>(s_Base + s_Imp->Name);

                if (_strnicmp(s_DllName, "xinput", 6) != 0 || !s_Imp->OriginalFirstThunk)
                    continue;

                auto* s_Names = reinterpret_cast<IMAGE_THUNK_DATA*>(s_Base + s_Imp->OriginalFirstThunk);
                auto* s_Funcs = reinterpret_cast<IMAGE_THUNK_DATA*>(s_Base + s_Imp->FirstThunk);

                for (; s_Names->u1.AddressOfData; ++s_Names, ++s_Funcs) {
                    void** s_Slot = reinterpret_cast<void**>(&s_Funcs->u1.Function);

                    if (IMAGE_SNAP_BY_ORDINAL(s_Names->u1.Ordinal)) {
                        // Ordinal 100 is XInputGetStateEx (includes the Guide button).
                        if (IMAGE_ORDINAL(s_Names->u1.Ordinal) == 100 && *s_Slot != HookedGetStateEx) {
                            g_RealGetStateEx = reinterpret_cast<XInputGetStateRaw>(*s_Slot);
                            s_Patched += PatchSlot(s_Slot, reinterpret_cast<void*>(&HookedGetStateEx));
                        }

                        continue;
                    }

                    auto* s_ByName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(s_Base + s_Names->u1.AddressOfData);

                    if (strcmp(s_ByName->Name, "XInputGetState") == 0 && *s_Slot != HookedGetState) {
                        g_RealGetState = reinterpret_cast<XInputGetStateRaw>(*s_Slot);
                        s_Patched += PatchSlot(s_Slot, reinterpret_cast<void*>(&HookedGetState));
                    }
                }
            }
        }

        return s_Patched;
    }
}

namespace {
    // XInput button bits (same values as XINPUT_GAMEPAD_*).
    constexpr uint16_t c_DpadUp = 0x0001;
    constexpr uint16_t c_DpadDown = 0x0002;
    constexpr uint16_t c_DpadLeft = 0x0004;
    constexpr uint16_t c_DpadRight = 0x0008;
    constexpr uint16_t c_L3 = 0x0040;
    constexpr uint16_t c_LB = 0x0100;
    constexpr uint16_t c_RB = 0x0200;
    constexpr uint16_t c_A = 0x1000;
    constexpr uint16_t c_B = 0x2000;
    constexpr uint16_t c_X = 0x4000;
    constexpr uint16_t c_Y = 0x8000;

    struct SXInputState {
        DWORD PacketNumber;
        WORD Buttons;
        BYTE LeftTrigger;
        BYTE RightTrigger;
        SHORT ThumbLX;
        SHORT ThumbLY;
        SHORT ThumbRX;
        SHORT ThumbRY;
    };

    constexpr int c_MaxActors = 500; // size of ZActorManager::m_aActors

    // An NPC that's actually in the level right now. The actor list also holds NPCs the mission
    // hasn't brought in yet (people who show up in a later scene); touching those early can break
    // story moments, so the "all NPCs" options skip them.
    bool IsPresent(const ZActor* p_Actor) {
        return p_Actor && p_Actor->m_bEnabled;
    }

    constexpr float c_MoveSpeeds[] = { 1.f, 1.5f, 2.f, 3.f, 5.f };
    constexpr int c_MoveSpeedCount = sizeof(c_MoveSpeeds) / sizeof(c_MoveSpeeds[0]);

    constexpr float c_Speeds[] = { 0.25f, 0.5f, 1.0f, 1.5f, 2.0f };
    constexpr int c_SpeedCount = sizeof(c_Speeds) / sizeof(c_Speeds[0]);

    // Repeat timings for holding a D-pad direction (seconds).
    constexpr float c_RepeatDelay = 0.35f;
    constexpr float c_RepeatRate = 0.09f;

    const char* OnOff(bool p_Value) { return p_Value ? "ON" : "OFF"; }

    float StickAxis(int16_t p_Value) {
        constexpr float c_DeadZone = 7849.f; // XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE
        const float s_Value = static_cast<float>(p_Value);

        if (std::fabs(s_Value) < c_DeadZone)
            return 0.f;

        const float s_Sign = s_Value > 0.f ? 1.f : -1.f;
        return s_Sign * (std::fabs(s_Value) - c_DeadZone) / (32767.f - c_DeadZone);
    }

    ZSpatialEntity* PlayerSpatial(const TEntityRef<ZHitman5>& p_Hitman) {
        if (!p_Hitman)
            return nullptr;

        return p_Hitman.m_entityRef.QueryInterface<ZSpatialEntity>();
    }
}

namespace {
    // ---- Readable names -----------------------------------------------------------------
    // The game's item / outfit data often only has internal names like
    // "PROP_MELEE_Katana_HOK_02" or "Outfit_BKK_Bellboy_M". These helpers pick a real name
    // when there is one, otherwise strip the codes and keep the words that say what it is.
    bool LooksHuman(const std::string& p_Str) {
        if (p_Str.empty() || p_Str.starts_with("UI_") || p_Str.find('_') != std::string::npos)
            return false;

        // "FiberWire" style (no spaces, camelCase) still gets cleaned up.
        if (p_Str.find(' ') == std::string::npos)
            for (size_t i = 1; i < p_Str.size(); ++i)
                if (std::isupper(static_cast<unsigned char>(p_Str[i])) && std::islower(static_cast<unsigned char>(p_Str[i - 1])))
                    return false;

        return std::ranges::any_of(p_Str, [](unsigned char c) { return std::islower(c); });
    }

    std::string CleanInternalName(const std::string& p_Raw) {
        static const std::unordered_set<std::string> c_Drop = {
            // generic prefixes / filler
            "outfit", "outfits", "npc", "char", "character", "hero", "generic", "unique", "default", "male", "female",
            "prop", "props", "item", "items", "fire", "arm", "firearm", "firearms", "weapon", "weapons", "gadget",
            "gadgets", "device", "pickup", "dlc", "ica", "unlockable", "unlock", "reward", "challenge", "mission",
            "contract", "contracts", "escalation", "level", "lvl", "mk", "base", "variant", "var", "custom", "new",
            "old", "test", "dev", "temp", "tmp", "geo", "mesh", "fx", "mp", "sp", "vr", "melee",
            // locations / codes
            "sap", "sapienza", "pa", "paris", "mar", "marrakesh", "bkk", "bangkok", "col", "colombia", "mia", "miami",
            "mum", "mumbai", "ws", "whittleton", "hok", "hokkaido", "nz", "sgail", "isle", "dub", "dubai", "dar",
            "dartmoor", "ber", "berlin", "chq", "chongqing", "men", "mendoza", "car", "carpathian", "hb", "ny",
            "rocky", "golden", "peacock", "flamingo", "hippo", "mongoose", "skunk", "magpie", "raccoon", "stingray",
            "bull", "snowcrane", "sheep", "wolverine", "edgy", "trapped", "fox", "elegant", "ancestral", "opulent",
            "rat", "falcon", "polarbear", "gecko", "octopus", "coastaltown", "greedy", "lilith", "flight", "tutorial",
            "h1", "h2", "h3", "s1", "s2", "s3"
        };

        std::vector<std::string> s_Words;
        std::string s_Word;

        auto Flush = [&] {
            if (s_Word.empty())
                return;

            std::string s_Lower = s_Word;
            std::ranges::transform(s_Lower, s_Lower.begin(), [](unsigned char c) { return std::tolower(c); });

            const bool s_IsCode = s_Lower.size() <= 1 ||
                std::ranges::all_of(s_Lower, [](unsigned char c) { return std::isdigit(c); }) ||
                (s_Lower[0] == 'v' && s_Lower.size() <= 3 && std::isdigit(static_cast<unsigned char>(s_Lower[1]))) ||
                (s_Lower.size() >= 16 && std::ranges::all_of(s_Lower, [](unsigned char c) { return std::isxdigit(c); }));

            if (!s_IsCode && !c_Drop.contains(s_Lower)) {
                s_Lower[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(s_Lower[0])));
                s_Words.push_back(s_Lower);
            }

            s_Word.clear();
        };

        for (size_t i = 0; i < p_Raw.size(); ++i) {
            const char c = p_Raw[i];

            if (c == '_' || c == ' ' || c == '-' || c == '.' || c == '/' || c == '[' || c == ']' || c == '(' || c == ')') {
                Flush();
                continue;
            }

            // Split camelCase ("FiberWire" -> "Fiber Wire").
            if (!s_Word.empty() && std::isupper(static_cast<unsigned char>(c)) &&
                std::islower(static_cast<unsigned char>(s_Word.back())))
                Flush();

            s_Word += c;
        }

        Flush();

        std::string s_Out;

        for (const auto& w : s_Words)
            s_Out += (s_Out.empty() ? "" : " ") + w;

        return s_Out;
    }

    // First real name among the candidates, else the first one cleaned up.
    std::string ReadableName(std::initializer_list<std::string> p_Candidates, const char* p_Fallback) {
        for (const auto& c : p_Candidates)
            if (LooksHuman(c))
                return c;

        for (const auto& c : p_Candidates) {
            if (c.empty() || c.starts_with("UI_"))
                continue;

            std::string s_Clean = CleanInternalName(c);

            if (!s_Clean.empty())
                return s_Clean;
        }

        return p_Fallback;
    }
}

DeckMenu::~DeckMenu() {
    g_BlockPad = false;
    g_MaskLT = false;
    g_MaskDpad = false;

    if (m_DisabledInputManager && Globals::InputActionManager)
        Globals::InputActionManager->m_bEnabled = true;

    const ZMemberDelegate<DeckMenu, void(const SGameUpdateEvent&)> s_Delegate(this, &DeckMenu::OnFrameUpdate);
    Globals::GameLoopManager->UnregisterFrameUpdate(s_Delegate, 1, EUpdateMode::eUpdatePlayMode);

    const ZMemberDelegate<DeckMenu, void(const SGameUpdateEvent&)> s_Always(this, &DeckMenu::OnAlwaysUpdate);
    Globals::GameLoopManager->UnregisterFrameUpdate(s_Always, 1, EUpdateMode::eUpdateAlways);

    if (m_FreeCam)
        DisableFreeCam();

    if (m_SpeedIndex != 2 && Globals::GameTimeManager)
        Globals::GameTimeManager->m_fGameTimeMultiplier = 1.0f;
}

void DeckMenu::Init() {
    for (const char* s_Dll : { "xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll" }) {
        if (HMODULE s_Module = LoadLibraryA(s_Dll)) {
            m_XInputGetState = reinterpret_cast<XInputGetStateFn>(GetProcAddress(s_Module, "XInputGetState"));

            if (m_XInputGetState) {
                Logger::Info("[DeckMenu] Using {} for controller input.", s_Dll);
                break;
            }
        }
    }

    if (!m_XInputGetState)
        Logger::Error("[DeckMenu] Could not load XInput - the controller menu will not open.");

    HMODULE s_Self = nullptr;
    GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(&PatchXInputImports), &s_Self
    );
    m_SelfModule = s_Self;

    const int s_Patched = PatchXInputImports(s_Self);
    Logger::Info("[DeckMenu] Patched {} XInput import(s) for controller blocking.", s_Patched);

    Hooks::ZEntitySceneContext_ClearScene->AddDetour(this, &DeckMenu::OnClearScene);
    Hooks::ZEvergreenCampaignManager_OnGenerate->AddDetour(this, &DeckMenu::ZEvergreenCampaignManager_OnGenerate);
    Hooks::ZSaveSlotManager_QuickSave->AddDetour(this, &DeckMenu::OnQuickSave);
    Hooks::ZInputAction_Digital->AddDetour(this, &DeckMenu::ZInputAction_Digital);
    Hooks::ZInputAction_Analog->AddDetour(this, &DeckMenu::ZInputAction_Analog);

    Hooks::ZHM5ItemWeapon_SetBulletsInMagazine->AddDetour(this, &DeckMenu::ZHM5ItemWeapon_SetBulletsInMagazine);
    Hooks::ZHitmanMorphemePostProcessor_UpdateWeaponRecoil->AddDetour(
        this, &DeckMenu::ZHitmanMorphemePostProcessor_UpdateWeaponRecoil
    );
    Hooks::ZHM5WeaponRecoilController_RecoilWeapon->AddDetour(this, &DeckMenu::ZHM5WeaponRecoilController_RecoilWeapon);
    Hooks::ZHM5ItemWeapon_FireProjectiles->AddDetour(this, &DeckMenu::ZHM5ItemWeapon_FireProjectiles);
    Hooks::ZHM5ItemWeapon_IsFiring->AddDetour(this, &DeckMenu::ZHM5ItemWeapon_IsFiring);
    Hooks::ZActor_YouGotHit->AddDetour(this, &DeckMenu::ZActor_YouGotHit);
    Hooks::ZSecuritySystemCameraManager_OnFrameUpdate->AddDetour(
        this, &DeckMenu::ZSecuritySystemCameraManager_OnFrameUpdate
    );
    Hooks::ZSecuritySystemCamera_FrameUpdate->AddDetour(this, &DeckMenu::ZSecuritySystemCamera_FrameUpdate);
}

void DeckMenu::LoadSettings() {
    // Cheats you had on last time come back on by themselves (saved in mods.ini under [DeckMenu]).
    m_Invincible = GetSettingBool("DeckMenu", "god_mode", false);
    m_Invisible = GetSettingBool("DeckMenu", "invisible", false);
    m_InfiniteAmmo = GetSettingBool("DeckMenu", "infinite_ammo", false);
    m_NoReload = GetSettingBool("DeckMenu", "no_reload", false);
    m_NoRecoil = GetSettingBool("DeckMenu", "no_recoil", false);
    m_PerfectAim = GetSettingBool("DeckMenu", "perfect_accuracy", false);
    m_RapidFire = GetSettingBool("DeckMenu", "rapid_fire", false);
    m_OneHitKill = GetSettingBool("DeckMenu", "one_hit_kills", false);
    m_WantWallPierce = GetSettingBool("DeckMenu", "wall_piercing", false);
    m_SpeedIndex = std::clamp(static_cast<int>(GetSettingInt("DeckMenu", "game_speed", 2)), 0, c_SpeedCount - 1);
    m_MoveSpeedIndex = std::clamp(static_cast<int>(GetSettingInt("DeckMenu", "move_speed", 0)), 0, c_MoveSpeedCount - 1);
    SaveSettings(); // records the loaded state so nothing is rewritten until you change something
}

void DeckMenu::SaveSettings() {
    // Only write when something actually changed (scrolling item lists shouldn't touch the file).
    char s_Sig[64];
    snprintf(s_Sig, sizeof(s_Sig), "%d%d%d%d%d%d%d%d%d|%d|%d", m_Invincible, m_Invisible, m_InfiniteAmmo, m_NoReload,
        m_NoRecoil, m_PerfectAim, m_RapidFire, m_OneHitKill, m_WallPierce || m_WantWallPierce, m_SpeedIndex,
        m_MoveSpeedIndex);

    if (m_SavedSignature == s_Sig)
        return;

    m_SavedSignature = s_Sig;

    SetSettingBool("DeckMenu", "god_mode", m_Invincible);
    SetSettingBool("DeckMenu", "invisible", m_Invisible);
    SetSettingBool("DeckMenu", "infinite_ammo", m_InfiniteAmmo);
    SetSettingBool("DeckMenu", "no_reload", m_NoReload);
    SetSettingBool("DeckMenu", "no_recoil", m_NoRecoil);
    SetSettingBool("DeckMenu", "perfect_accuracy", m_PerfectAim);
    SetSettingBool("DeckMenu", "rapid_fire", m_RapidFire);
    SetSettingBool("DeckMenu", "one_hit_kills", m_OneHitKill);
    SetSettingBool("DeckMenu", "wall_piercing", m_WallPierce || m_WantWallPierce);
    SetSettingInt("DeckMenu", "game_speed", m_SpeedIndex);
    SetSettingInt("DeckMenu", "move_speed", m_MoveSpeedIndex);
}

void DeckMenu::OnEngineInitialized() {
    LoadSettings();

    const ZMemberDelegate<DeckMenu, void(const SGameUpdateEvent&)> s_Delegate(this, &DeckMenu::OnFrameUpdate);
    Globals::GameLoopManager->RegisterFrameUpdate(s_Delegate, 1, EUpdateMode::eUpdatePlayMode);

    const ZMemberDelegate<DeckMenu, void(const SGameUpdateEvent&)> s_Always(this, &DeckMenu::OnAlwaysUpdate);
    Globals::GameLoopManager->RegisterFrameUpdate(s_Always, 1, EUpdateMode::eUpdateAlways);
}

void DeckMenu::OnDrawMenu() {
    // Entry in the SDK's own (keyboard/mouse) menu bar, in case it's ever useful.
    if (ImGui::Button(ICON_MD_SPORTS_ESPORTS " DECK MENU")) {
        SetMenuOpen(!m_MenuOpen);
    }
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

bool DeckMenu::ReadPad(SPad& p_Pad) {
    p_Pad = {};

    if (!m_XInputGetState)
        return false;

    SXInputState s_State {};

    // Try the last working pad first, then the others.
    for (int i = 0; i < 4; ++i) {
        const int s_Index = (m_PadIndex + i) % 4;

        if (m_XInputGetState(s_Index, &s_State) == ERROR_SUCCESS) {
            m_PadIndex = s_Index;
            p_Pad.Buttons = s_State.Buttons;
            p_Pad.LeftX = s_State.ThumbLX;
            p_Pad.LeftY = s_State.ThumbLY;
            p_Pad.LT = s_State.LeftTrigger > 128;
            p_Pad.RT = s_State.RightTrigger > 128;
            p_Pad.RightX = s_State.ThumbRX;
            p_Pad.RightY = s_State.ThumbRY;
            p_Pad.LTValue = s_State.LeftTrigger / 255.f;
            p_Pad.RTValue = s_State.RightTrigger / 255.f;
            p_Pad.Connected = true;
            return true;
        }
    }

    return false;
}

void DeckMenu::OnFrameUpdate(const SGameUpdateEvent& p_UpdateEvent) {
    const float s_RealDelta = static_cast<float>(p_UpdateEvent.m_RealTimeDelta.ToSeconds());
    m_LastRealDelta = s_RealDelta;


    if (!m_ShownWelcome && SDK()->GetLocalPlayer()) {
        m_ShownWelcome = true;
        const bool s_Restored = m_Invincible || m_Invisible || m_InfiniteAmmo || m_NoReload || m_NoRecoil ||
            m_PerfectAim || m_RapidFire || m_OneHitKill || m_WantWallPierce || m_WallPierce || m_SpeedIndex != 2 ||
            m_MoveSpeedIndex != 0;

        Toast(s_Restored ? "DECK MENU BY BLOCKS READY  -  YOUR CHEATS ARE BACK ON"
                         : "DECK MENU BY BLOCKS READY  -  LB + RB + DOWN");
    }

    SPad s_Pad;
    ReadPad(s_Pad);

    HandleMenuInput(s_Pad, s_RealDelta);
    ApplyPersistentCheats();
    UpdateNoclip(s_Pad, s_RealDelta);
    UpdateMoveSpeed();

    if (!m_FreeCam && !m_MenuOpen)
        UpdateForge(s_Pad, s_Pad.Buttons & ~m_PrevButtons, s_RealDelta, false);

    m_PrevButtons = s_Pad.Buttons;
    m_PrevLT = s_Pad.LT;
    m_PrevRT = s_Pad.RT;

    // Keep the game from reading the controller while the menu is up (and until buttons are released).
    if (m_BlockGameInput && !m_MenuOpen && s_Pad.Buttons == 0 && !s_Pad.LT && !s_Pad.RT)
        m_BlockGameInput = false;

    UpdateInputBlock();
}

void DeckMenu::HandleMenuInput(const SPad& p_Pad, float p_RealDelta) {
    const uint16_t s_Pressed = p_Pad.Buttons & ~m_PrevButtons;
    const bool s_ComboHeld = (p_Pad.Buttons & c_LB) && (p_Pad.Buttons & c_RB);

    if (m_FreeCam)
        return; // the free camera has the controller (B leaves it)

    if (s_ComboHeld && (s_Pressed & c_DpadDown)) {
        SetMenuOpen(!m_MenuOpen);
        return;
    }

    // Quick save / load shortcuts (menu closed): LB + RB + Left saves, LB + RB + Right loads.
    if (!m_MenuOpen && s_ComboHeld && (s_Pressed & (c_DpadLeft | c_DpadRight))) {
        m_BlockGameInput = true; // don't let the D-pad press also reach the game
        DoQuickSave((s_Pressed & c_DpadRight) != 0);
        return;
    }

    if (!m_MenuOpen)
        return;

    if (s_Pressed & c_B) {
        if (m_Menu != EMenu::Main) {
            m_Menu = EMenu::Main;
            m_Selected = m_MainSelected;
        }
        else {
            SetMenuOpen(false);
        }

        return;
    }

    // Directional buttons with hold-to-repeat.
    uint16_t s_Fire = s_Pressed & (c_DpadUp | c_DpadDown | c_DpadLeft | c_DpadRight);
    const uint16_t s_HeldDir = p_Pad.Buttons & (c_DpadUp | c_DpadDown | c_DpadLeft | c_DpadRight);

    if (s_Fire) {
        m_RepeatButton = s_Fire;
        m_RepeatTimer = c_RepeatDelay;
        m_RepeatHeld = 0.f;
    }
    else if (s_HeldDir && (s_HeldDir & m_RepeatButton)) {
        m_RepeatTimer -= p_RealDelta;
        m_RepeatHeld += p_RealDelta;

        if (m_RepeatTimer <= 0.f) {
            s_Fire = m_RepeatButton;
            m_RepeatTimer = c_RepeatRate;
        }
    }
    else {
        m_RepeatButton = 0;
    }

    const auto& s_Items = MenuItems(m_Menu);
    const int s_Count = static_cast<int>(s_Items.size());

    if (s_Fire & c_DpadUp)
        m_Selected = (m_Selected + s_Count - 1) % s_Count;

    if (s_Fire & c_DpadDown)
        m_Selected = (m_Selected + 1) % s_Count;

    const EItem s_Item = s_Items[std::min(m_Selected.load(), s_Count - 1)];

    if (IsSubmenu(s_Item)) {
        if ((s_Pressed & c_A) || (s_Fire & c_DpadRight)) {
            m_MainSelected = m_Selected;
            m_Menu = s_Item == EItem::SubSelf ? EMenu::Self
                : s_Item == EItem::SubWeapons ? EMenu::Weapons
                : s_Item == EItem::SubNpcs ? EMenu::Npcs
                : s_Item == EItem::SubItems ? EMenu::Items
                : s_Item == EItem::SubFreelancer ? EMenu::Freelancer
                : s_Item == EItem::SubMovement ? EMenu::Movement
                : EMenu::World;
            m_Selected = 0;

            if (m_Menu == EMenu::Npcs)
                CycleNpcPick(0);

            if (m_Menu == EMenu::Items)
                CycleCategoryPick(0);

            if (m_Menu == EMenu::World)
                CycleOutfitPick(0);
        }

        return;
    }

    // Triggers jump 10 at a time in the long pickers.
    if (s_Item == EItem::ItemPick || s_Item == EItem::OutfitPick || s_Item == EItem::NpcPick ||
        s_Item == EItem::ItemCategory) {
        if (p_Pad.LT && !m_PrevLT)
            Activate(s_Item, -10);

        if (p_Pad.RT && !m_PrevRT)
            Activate(s_Item, +10);
    }

    // In the long pickers, holding Left/Right speeds up: 1 at a time, then 3, then 10.
    const bool s_IsPicker = s_Item == EItem::ItemPick || s_Item == EItem::OutfitPick || s_Item == EItem::NpcPick;
    const int s_Jump = !s_IsPicker || m_RepeatHeld < 1.2f ? 1 : (m_RepeatHeld < 2.5f ? 3 : 10);

    if (s_Fire & c_DpadLeft)
        Activate(s_Item, -s_Jump);

    if (s_Fire & c_DpadRight)
        Activate(s_Item, +s_Jump);

    if (s_Pressed & c_A)
        Activate(s_Item, 0);
}

const std::vector<DeckMenu::EItem>& DeckMenu::MenuItems(EMenu p_Menu) {
    static const std::vector<EItem> s_Main {
        EItem::SubSelf, EItem::SubMovement, EItem::SubWeapons, EItem::SubNpcs, EItem::SubItems, EItem::SubWorld,
        EItem::SubFreelancer
    };
    static const std::vector<EItem> s_Freelancer { EItem::RevealLeader, EItem::CampaignSeed };
    static const std::vector<EItem> s_Self {
        EItem::Invincible, EItem::RefillHealth, EItem::Invisible, EItem::FixMovement
    };
    static const std::vector<EItem> s_Movement {
        EItem::MoveSpeed, EItem::Noclip, EItem::FreeCam, EItem::QuickSave, EItem::QuickLoad, EItem::SavePos, EItem::LoadPos
    };
    static const std::vector<EItem> s_Weapons {
        EItem::InfiniteAmmo, EItem::NoReload, EItem::NoRecoil, EItem::PerfectAim, EItem::RapidFire, EItem::OneHitKill,
        EItem::WallPierce
    };
    static const std::vector<EItem> s_Npcs {
        EItem::NpcPick, EItem::NpcBring, EItem::NpcGoTo, EItem::NpcKill, EItem::NpcRevive, EItem::KillAll, EItem::ReviveAll,
        EItem::SpawnNpc, EItem::HideBodies, EItem::NpcsToMe
    };
    static const std::vector<EItem> s_World {
        EItem::GameSpeed, EItem::Forge, EItem::OutfitPick, EItem::StealOutfit, EItem::ItemsToMe
    };
    static const std::vector<EItem> s_Items {
        EItem::ItemCategory, EItem::ItemPick, EItem::SpawnInWorld, EItem::KeyHacker
    };

    switch (p_Menu) {
        case EMenu::Self: return s_Self;
        case EMenu::Weapons: return s_Weapons;
        case EMenu::Npcs: return s_Npcs;
        case EMenu::Items: return s_Items;
        case EMenu::World: return s_World;
        case EMenu::Freelancer: return s_Freelancer;
        case EMenu::Movement: return s_Movement;
        default: return s_Main;
    }
}

const char* DeckMenu::MenuTitle(EMenu p_Menu) {
    switch (p_Menu) {
        case EMenu::Self: return "SELF";
        case EMenu::Weapons: return "WEAPONS";
        case EMenu::Npcs: return "NPCS";
        case EMenu::Items: return "ITEMS";
        case EMenu::Freelancer: return "FREELANCER";
        case EMenu::Movement: return "MOVEMENT";
        case EMenu::World: return "WORLD";
        default: return "MAIN MENU";
    }
}

bool DeckMenu::IsSubmenu(EItem p_Item) {
    return p_Item == EItem::SubSelf || p_Item == EItem::SubWeapons || p_Item == EItem::SubNpcs || p_Item == EItem::SubItems ||
        p_Item == EItem::SubWorld || p_Item == EItem::SubFreelancer ||
        p_Item == EItem::SubMovement;
}

void DeckMenu::UpdateInputBlock() {
    const bool s_Block = m_MenuOpen || m_BlockGameInput || m_FreeCam;
    g_BlockPad = s_Block;

    // Also switch off the game's whole input-action system (movement, actions, menus, wheel).
    if (Globals::InputActionManager) {
        if (s_Block) {
            Globals::InputActionManager->m_bEnabled = false;
            m_DisabledInputManager = true;
        }
        else if (m_DisabledInputManager) {
            Globals::InputActionManager->m_bEnabled = true;
            m_DisabledInputManager = false;
        }
    }

    // Late-loaded modules (or the game re-resolving XInput) get patched again occasionally.
    if (s_Block && !m_PatchedOnOpen) {
        PatchXInputImports(static_cast<HMODULE>(m_SelfModule));
        m_PatchedOnOpen = true;
    }
}

void DeckMenu::SetMenuOpen(bool p_Open) {
    m_MenuOpen = p_Open;
    m_RepeatButton = 0;

    if (p_Open) {
        m_BlockGameInput = true;
        m_PatchedOnOpen = false;
        g_BlockPad = true;
        m_Menu = EMenu::Main;
        m_Selected = 0;
    }
}

DEFINE_PLUGIN_DETOUR(DeckMenu, bool, ZInputAction_Digital, ZInputAction* th, int32_t controllerId) {
    if (m_MenuOpen || m_BlockGameInput)
        return HookResult(HookAction::Return(), false);

    return HookResult<bool>(HookAction::Continue());
}

DEFINE_PLUGIN_DETOUR(DeckMenu, float, ZInputAction_Analog, ZInputAction* th, int32_t controllerId) {
    if (m_MenuOpen || m_BlockGameInput)
        return HookResult(HookAction::Return(), 0.f);

    return HookResult<float>(HookAction::Continue());
}

// ---------------------------------------------------------------------------
// Menu items
// ---------------------------------------------------------------------------

std::string DeckMenu::ItemLabel(EItem p_Item) const {
    switch (p_Item) {
        case EItem::Invincible: return "God mode";
        case EItem::RefillHealth: return "Refill health";
        case EItem::Invisible: return "Invisible";
        case EItem::InfiniteAmmo: return "Infinite ammo";
        case EItem::NoReload: return "No reload";
        case EItem::NoRecoil: return "No recoil";
        case EItem::PerfectAim: return "Perfect accuracy";
        case EItem::RapidFire: return "Rapid fire";
        case EItem::OneHitKill: return "One-hit kills";
        case EItem::Noclip: return "Fly / noclip";
        case EItem::GameSpeed: return "Game speed";
        case EItem::StealOutfit: return "Take nearest outfit";
        case EItem::ItemsToMe: return "Bring all items";
        case EItem::NpcsToMe: return "Bring all NPCs";
        case EItem::NpcPick: return "NPC";
        case EItem::NpcBring: return "Bring them to me";
        case EItem::NpcGoTo: return "Go to them";
        case EItem::NpcKill: return "Kill them";
        case EItem::NpcRevive: return "Revive them";
        case EItem::KillAll: return "Kill everyone";
        case EItem::ReviveAll: return "Revive everyone";
        case EItem::QuickSave: return "Quick save";
        case EItem::QuickLoad: return "Quick load";
        case EItem::WallPierce: return "Bullets go through walls";
        case EItem::MoveSpeed: return "47's speed";
        case EItem::ItemCategory: return "Category";
        case EItem::ItemPick: return "Give item";
        case EItem::SubItems: return "Items";
        case EItem::SubFreelancer: return "Freelancer";
        case EItem::SubMovement: return "Movement";
        case EItem::RevealLeader: return "Reveal the leader";
        case EItem::CampaignSeed: return "Campaign layout";
        case EItem::OutfitPick: return "Wear outfit";
        case EItem::SavePos: return "Save position";
        case EItem::FixMovement: return "Fix stuck 47";
        case EItem::FreeCam: return "Free camera";
        case EItem::Forge: return "Forge (move objects)";
        case EItem::SpawnInWorld: return "Spawn it in front of you";
        case EItem::LoadPos: return "Load position";
        case EItem::SpawnNpc: return "Spawn NPC";
        case EItem::HideBodies: return "Hide all bodies";
        case EItem::KeyHacker: return "Get key hacker + lockpick";
        case EItem::SubSelf: return "Self";
        case EItem::SubNpcs: return "NPCs";
        case EItem::SubWeapons: return "Weapons";
        case EItem::SubWorld: return "World";
        default: return "";
    }
}

std::string DeckMenu::ItemValue(EItem p_Item) const {
    switch (p_Item) {
        case EItem::Invincible: return OnOff(m_Invincible);
        case EItem::Invisible: return OnOff(m_Invisible);
        case EItem::InfiniteAmmo: return OnOff(m_InfiniteAmmo);
        case EItem::NoReload: return OnOff(m_NoReload);
        case EItem::NoRecoil: return OnOff(m_NoRecoil);
        case EItem::PerfectAim: return OnOff(m_PerfectAim);
        case EItem::RapidFire: return OnOff(m_RapidFire);
        case EItem::OneHitKill: return OnOff(m_OneHitKill);
        case EItem::Noclip: return OnOff(m_Noclip);
        case EItem::Forge: return OnOff(m_Forge);
        case EItem::WallPierce: return OnOff(m_WallPierce || m_WantWallPierce);
        case EItem::MoveSpeed: {
            char s_Buf[32];
            snprintf(s_Buf, sizeof(s_Buf), "<  %.2gx  >", c_MoveSpeeds[m_MoveSpeedIndex]);
            return s_Buf;
        }
        case EItem::CampaignSeed:
            return m_SeedMode == 0 ? "<  Normal  >" : m_SeedMode == 1 ? "<  Random  >" : "<  Repeat last  >";
        case EItem::NpcPick:
        case EItem::ItemCategory:
        case EItem::ItemPick:
        case EItem::OutfitPick: {
            std::scoped_lock s_Lock(const_cast<std::mutex&>(m_ToastMutex));
            const std::string& s_Src = p_Item == EItem::NpcPick ? m_NpcPickName
                : p_Item == EItem::ItemCategory ? m_CategoryPickName
                : p_Item == EItem::ItemPick ? m_ItemPickName : m_OutfitPickName;
            return "\x01" + (s_Src.empty() ? std::string("none") : s_Src); // \x01 marks a picker
        }
        case EItem::GameSpeed: {
            char s_Buf[32];
            snprintf(s_Buf, sizeof(s_Buf), "<  %.2gx  >", c_Speeds[m_SpeedIndex]);
            return s_Buf;
        }
        case EItem::SubSelf:
        case EItem::SubNpcs:
        case EItem::SubItems:
        case EItem::SubFreelancer:
        case EItem::SubMovement:
        case EItem::SubWeapons:
        case EItem::SubWorld: return ">";
        default: return "";
    }
}

void DeckMenu::Activate(EItem p_Item, int p_Direction) {
    ActivateImpl(p_Item, p_Direction);
    SaveSettings();
}

void DeckMenu::ActivateImpl(EItem p_Item, int p_Direction) {
    m_PopItem = static_cast<int>(p_Item);
    ++m_PopCounter;

    // Left/right only matters for value items; for toggles it acts like A.
    if (p_Item == EItem::NpcPick) {
        CycleNpcPick(p_Direction == 0 ? 1 : p_Direction);
        return;
    }

    if (p_Item == EItem::ItemCategory) {
        CycleCategoryPick(p_Direction == 0 ? 1 : p_Direction);
        return;
    }

    if (p_Item == EItem::ItemPick) {
        if (p_Direction != 0)
            CycleItemPick(p_Direction);
        else
            GivePickedItem();

        return;
    }

    if (p_Item == EItem::OutfitPick) {
        if (p_Direction != 0)
            CycleOutfitPick(p_Direction);
        else
            WearPickedOutfit();

        return;
    }

    if (p_Item == EItem::MoveSpeed) {
        const int s_Step = p_Direction == 0 ? 1 : p_Direction;
        m_MoveSpeedIndex = (m_MoveSpeedIndex + s_Step + c_MoveSpeedCount) % c_MoveSpeedCount;
        m_HaveLastPos = false;
        return;
    }

    if (p_Item == EItem::CampaignSeed) {
        const int s_Step = p_Direction == 0 ? 1 : p_Direction;
        m_SeedMode = (m_SeedMode + s_Step + 3) % 3;

        if (m_SeedMode == 2 && !m_HaveLastSeed)
            Toast("Start a campaign first - its layout will be the one repeated");
        else
            Toast(m_SeedMode == 0 ? "Next campaign: the game picks" : m_SeedMode == 1 ? "Next campaign: random layout"
                : "Next campaign: same as the last one (" + std::to_string(m_LastSeed) + ")");

        return;
    }

    if (p_Item == EItem::GameSpeed) {
        const int s_Step = p_Direction == 0 ? 1 : p_Direction;
        m_SpeedIndex = (m_SpeedIndex + s_Step + c_SpeedCount) % c_SpeedCount;

        if (Globals::GameTimeManager)
            Globals::GameTimeManager->m_fGameTimeMultiplier = c_Speeds[m_SpeedIndex];

        return;
    }

    // Actions only fire on A.
    const bool s_IsAction = p_Item == EItem::RefillHealth || p_Item == EItem::StealOutfit ||
        p_Item == EItem::ItemsToMe || p_Item == EItem::NpcsToMe || p_Item == EItem::SpawnNpc ||
        p_Item == EItem::HideBodies || p_Item == EItem::KeyHacker || p_Item == EItem::NpcBring ||
        p_Item == EItem::NpcGoTo || p_Item == EItem::NpcKill || p_Item == EItem::NpcRevive ||
        p_Item == EItem::SavePos || p_Item == EItem::LoadPos || p_Item == EItem::FixMovement ||
        p_Item == EItem::KillAll || p_Item == EItem::FreeCam || p_Item == EItem::SpawnInWorld ||
        p_Item == EItem::RevealLeader ||
        p_Item == EItem::ReviveAll || p_Item == EItem::QuickSave || p_Item == EItem::QuickLoad;

    if (s_IsAction && p_Direction != 0)
        return;

    auto s_Hitman = SDK()->GetLocalPlayer();

    switch (p_Item) {
        case EItem::Invincible:
            m_Invincible = !m_Invincible;
            SyncAICripple();
            break;

        case EItem::RefillHealth:
            if (s_Hitman && s_Hitman.m_pInterfaceRef->m_pHealth) {
                auto* s_Health = s_Hitman.m_pInterfaceRef->m_pHealth;
                s_Health->m_fHitPoints.Set(s_Health->m_fMaxHitPoints.Get());
                Toast("Health refilled");
            }
            break;

        case EItem::Invisible:
            m_Invisible = !m_Invisible;
            SyncAICripple();
            break;

        case EItem::InfiniteAmmo:
            SetInfiniteAmmo(!m_InfiniteAmmo);
            break;

        case EItem::NoReload: m_NoReload = !m_NoReload; break;
        case EItem::NoRecoil: m_NoRecoil = !m_NoRecoil; break;
        case EItem::PerfectAim: m_PerfectAim = !m_PerfectAim; break;
        case EItem::RapidFire: m_RapidFire = !m_RapidFire; break;
        case EItem::OneHitKill: m_OneHitKill = !m_OneHitKill; break;

        case EItem::Noclip:
            SetNoclip(!m_Noclip);
            break;

        case EItem::StealOutfit: StealNearestOutfit(); break;
        case EItem::ItemsToMe: TeleportItemsToPlayer(); break;
        case EItem::NpcsToMe: TeleportNpcsToPlayer(); break;
        case EItem::SpawnNpc: SpawnNpc(); break;

        case EItem::Forge:
            m_Forge = !m_Forge;
            g_MaskLT = m_Forge.load();

            if (!m_Forge)
                ForgeRelease();
            else
                Toast("Forge: aim and hold LT to grab. D-pad: push/pull, spin. Let go to drop");
            break;
        case EItem::HideBodies: HideBodies(); break;
        case EItem::KeyHacker: GiveDoorTools(); break;
        case EItem::NpcBring: MoveNpcToPlayer(); break;
        case EItem::FixMovement: FixMovement(); break;
        case EItem::NpcGoTo: TeleportToNpc(); break;
        case EItem::NpcKill: KillNpc(false); break;
        case EItem::NpcRevive: KillNpc(true); break;
        case EItem::KillAll: KillEveryone(); break;
        case EItem::ReviveAll: ReviveEveryone(); break;
        case EItem::WallPierce:
            if (m_WantWallPierce && !m_WallPierce)
                m_WantWallPierce = false; // was waiting to switch on; treat the press as "off"
            else
                SetWallPierce(!m_WallPierce);
            break;

        case EItem::QuickSave:
        case EItem::QuickLoad:
            SetMenuOpen(false); // close first so the save doesn't capture the menu state
            DoQuickSave(p_Item == EItem::QuickLoad);
            break;
        case EItem::SpawnInWorld: SpawnPickedItemInWorld(); break;
        case EItem::RevealLeader: RevealLeader(); break;

        case EItem::FreeCam:
            if (!SDK()->GetLocalPlayer()) {
                Toast("Load into a level first");
                break;
            }

            m_WantFreeCam = true; // starts once the menu has closed
            SetMenuOpen(false);
            break;

        case EItem::SavePos:
            if (auto* s_Spatial = PlayerSpatial(s_Hitman)) {
                m_SavedPos = s_Spatial->GetObjectToWorldMatrix();
                m_HasSavedPos = true;
                Toast("Position saved");
            }
            break;

        case EItem::LoadPos:
            if (!m_HasSavedPos) {
                Toast("Save a position first");
            }
            else if (auto* s_Spatial = PlayerSpatial(s_Hitman)) {
                s_Spatial->SetObjectToWorldMatrixFromEditor(m_SavedPos);

                if (m_Noclip)
                    m_NoclipPosition = m_SavedPos;

                Toast("Position loaded");
            }
            break;

        default: break;
    }
}

namespace {
    std::string OutfitDisplayName(const ZGlobalOutfitKit* p_Kit);
}

void DeckMenu::ApplyPersistentCheats() {
    auto s_Hitman = SDK()->GetLocalPlayer();

    if (!s_Hitman) {
        m_AliveTime = 0.f;
        return;
    }

    // A restart (e.g. after dying) can give us a new 47 without a full level unload. Drop the
    // helper entities tied to the old one so nothing keeps him restricted.
    // Dying while flying used to leave 47 frozen after the respawn, because the "can't move"
    // permission outlives him. Remember it, and put the defaults back once he's alive again.
    const auto* s_Health = s_Hitman.m_pInterfaceRef->m_pHealth;
    const bool s_IsDead = s_Health && s_Health->m_fHitPoints.Get() <= 0.f;

    if (s_IsDead) {
        if (m_Noclip) {
            m_NeedMovementReset = true;
            m_Noclip = false;
            m_NoclipBox = {}; // the game cleans this up with the old 47
        }

        m_AliveTime = 0.f;
        return;
    }

    if (s_Hitman.m_pInterfaceRef != m_LastHitman) {
        if (m_Noclip)
            m_NeedMovementReset = true;

        m_LastHitman = s_Hitman.m_pInterfaceRef;
        ReleaseHelpers(false); // the old 47 may already be gone

        // Remember what 47 started the mission in, for the outfit picker.
        ZHitman5* s_H = s_Hitman.m_pInterfaceRef;
        m_StartOutfit = {};

        if (s_H->m_rOutfitKit && s_H->m_rOutfitKit.m_pInterfaceRef) {
            m_StartOutfit = { s_H->m_rOutfitKit, s_H->m_nOutfitCharset, s_H->m_nOutfitVariation,
                OutfitDisplayName(s_H->m_rOutfitKit.m_pInterfaceRef) };
        }

        m_Outfits.clear();
        m_AliveTime = 0.f;
    }

    m_AliveTime += m_LastRealDelta;

    if (m_NeedMovementReset && m_AliveTime >= 1.f) {
        m_NeedMovementReset = false;
        Functions::ZHM5CrippleBox_SetDataOnHitman->Call(s_Hitman, true);
        Toast("Movement restored");
    }

    // Give the level a few seconds to finish starting before re-applying anything.
    if (m_AliveTime < 3.f)
        return;

    // God mode / invisibility use an entity that is lost on level change; recreate it.
    if ((m_Invincible || m_Invisible) && !m_AICripple)
        SyncAICripple();

    // Invisibility: tell the game 47 is hiding (like being in a closet) every frame, so NPCs
    // and cameras can't see him. Offset from the current ZHMModSDK (ZHitman5::m_bIsHiding).
    bool& s_IsHiding = *reinterpret_cast<bool*>(reinterpret_cast<uint8_t*>(s_Hitman.m_pInterfaceRef) + 0xF8C);

    if (m_Invisible)
        s_IsHiding = true;
    else if (m_WasInvisible)
        s_IsHiding = false;

    m_WasInvisible = m_Invisible;

    // Wall-piercing remembered from last time: switch it on once the level's data is there.
    if (m_WantWallPierce && !m_WallPierce)
        SetWallPierce(true, true);

    // Keep the chosen game speed even if something else resets it.
    if (m_SpeedIndex != 2 && Globals::GameTimeManager &&
        Globals::GameTimeManager->m_fGameTimeMultiplier != c_Speeds[m_SpeedIndex]) {
        Globals::GameTimeManager->m_fGameTimeMultiplier = c_Speeds[m_SpeedIndex];
    }

    // Infinite ammo uses an entity that is lost on level change; recreate it.
    if (m_InfiniteAmmo && !m_AmmoBox)
        SetInfiniteAmmo(true);
}

// ---------------------------------------------------------------------------
// Cripple boxes (used for infinite ammo and to freeze 47 while flying)
// ---------------------------------------------------------------------------

void DeckMenu::ReleaseHelpers(bool p_HitmanValid) {
    // Turn noclip off cleanly (gives movement back) and delete every helper entity we made.
    if (m_NoclipBox && p_HitmanValid) {
        if (auto* s_Box = m_NoclipBox.QueryInterface<ZHM5CrippleBox>()) {
            AllowEverythingPublic(s_Box);
            Functions::ZHM5CrippleBox_UpdateFlags->Call(s_Box);
        }

        if (auto s_Hitman = SDK()->GetLocalPlayer())
            Functions::ZHM5CrippleBox_SetDataOnHitman->Call(s_Hitman, true);
    }

    DeleteCrippleBox(m_NoclipBox);
    DeleteCrippleBox(m_AmmoBox);
    DeleteCrippleBox(m_AICripple);
    m_Noclip = false;
}

void DeckMenu::FixMovement() {
    ReleaseHelpers(true);

    m_BlockGameInput = false;
    UpdateInputBlock();

    if (Globals::InputActionManager)
        Globals::InputActionManager->m_bEnabled = true;

    if (auto s_Hitman = SDK()->GetLocalPlayer()) {
        *reinterpret_cast<bool*>(reinterpret_cast<uint8_t*>(s_Hitman.m_pInterfaceRef) + 0xF8C) = false;

        // Put every one of 47's movement/action permissions back to the game's defaults.
        Functions::ZHM5CrippleBox_SetDataOnHitman->Call(s_Hitman, true);
    }

    // Cheats that use helpers come back on by themselves in a few seconds.
    m_AliveTime = 0.f;
    Toast("Movement reset");
}

namespace {
    // A fresh cripple box doesn't reliably start with "everything allowed", and whatever it
    // doesn't allow is taken away from 47 (that's what locked him in place after a restart).
    // So switch every permission on explicitly, then turn off only what we actually want.
    void AllowEverything(ZHM5CrippleBox* p_Box) {
        auto* s_First = &p_Box->m_bAllowBaseMovements;
        auto* s_Last = &p_Box->m_bOpenPauseMenu;

        for (bool* b = s_First; b <= s_Last; ++b)
            *b = true;

        p_Box->m_bInSequence = false;
        p_Box->m_bNoSnapSneak = false;
        p_Box->m_bVRTurn = false;
        p_Box->m_bVRThrow = false;
    }
}

void DeckMenu::AllowEverythingPublic(ZHM5CrippleBox* p_Box) {
    AllowEverything(p_Box);
}

bool DeckMenu::SpawnCrippleBox(ZEntityRef& p_Out) {
    return SpawnFromFactory(p_Out, ResId<"[modules:/zhm5cripplebox.class].pc_entitytype">);
}

void DeckMenu::SyncAICripple() {
    if (!SDK()->GetLocalPlayer())
        return; // retried from ApplyPersistentCheats once in a level

    if (!m_AICripple && !SpawnFromFactory(m_AICripple, ResId<"[modules:/zaicrippleentity.class].pc_entitytype">))
        return;

    m_AICripple.SignalInputPin(ZString(std::string_view(m_Invincible ? "SetHeroInvincible" : "SetHeroVulnerable")));
    m_AICripple.SignalInputPin(ZString(std::string_view(m_Invisible ? "SetHeroHidden" : "SetHeroVisible")));
}

bool DeckMenu::SpawnFromFactory(ZEntityRef& p_Out, const ZRuntimeResourceID& p_FactoryId) {
    if (!Globals::Hitman5Module || !Globals::Hitman5Module->m_pEntitySceneContext)
        return false;

    const auto s_Scene = Globals::Hitman5Module->m_pEntitySceneContext->m_pScene;

    if (!s_Scene)
        return false;

    TResourcePtr<ZTemplateEntityFactory> s_Factory;
    Globals::ResourceManager->LoadResource(s_Factory, p_FactoryId);

    if (!s_Factory)
        return false;

    SExternalReferences s_ExternalRefs;
    Functions::ZEntityManager_NewEntity->Call(
        Globals::EntityManager, p_Out, "", s_Factory, s_Scene.m_entityRef, s_ExternalRefs, -1
    );

    return static_cast<bool>(p_Out);
}

void DeckMenu::DeleteCrippleBox(ZEntityRef& p_Box) {
    if (p_Box) {
        Functions::ZEntityManager_DeleteEntity->Call(Globals::EntityManager, p_Box, {});
        p_Box = {};
    }
}

void DeckMenu::SetInfiniteAmmo(bool p_Enabled) {
    m_InfiniteAmmo = p_Enabled;

    if (!p_Enabled) {
        DeleteCrippleBox(m_AmmoBox);
        return;
    }

    auto s_Hitman = SDK()->GetLocalPlayer();

    if (!s_Hitman || (!m_AmmoBox && !SpawnCrippleBox(m_AmmoBox)))
        return; // stays enabled; ApplyPersistentCheats retries once in a level

    auto* s_Box = m_AmmoBox.QueryInterface<ZHM5CrippleBox>();
    AllowEverything(s_Box);
    s_Box->m_bActivateOnStart = true;
    s_Box->m_rHitmanCharacter = s_Hitman;
    s_Box->m_bLimitedAmmo = false;
    s_Box->Activate(0);
}

void DeckMenu::SetNoclip(bool p_Enabled) {
    auto s_Hitman = SDK()->GetLocalPlayer();
    auto* s_Spatial = PlayerSpatial(s_Hitman);

    if (p_Enabled && !s_Spatial) {
        Toast("Load into a level first");
        return;
    }

    m_Noclip = p_Enabled;

    if (p_Enabled) {
        m_NoclipPosition = s_Spatial->GetObjectToWorldMatrix();

        if (!m_NoclipBox && !SpawnCrippleBox(m_NoclipBox)) {
            m_Noclip = false;
            return;
        }

        auto* s_Box = m_NoclipBox.QueryInterface<ZHM5CrippleBox>();
        AllowEverything(s_Box);
        s_Box->m_bActivateOnStart = true;
        s_Box->m_rHitmanCharacter = s_Hitman;
        s_Box->m_bMovementAllowed = false;
        s_Box->Activate(0);

        Toast("Flying - left stick moves, click it for speed");
    }
    else if (m_NoclipBox) {
        auto* s_Box = m_NoclipBox.QueryInterface<ZHM5CrippleBox>();
        AllowEverything(s_Box);
        Functions::ZHM5CrippleBox_UpdateFlags->Call(s_Box);
        DeleteCrippleBox(m_NoclipBox);

        // Give 47 back the game's default permissions, then re-apply infinite ammo if it's on.
        if (s_Hitman)
            Functions::ZHM5CrippleBox_SetDataOnHitman->Call(s_Hitman, true);

        if (m_InfiniteAmmo && m_AmmoBox)
            SetInfiniteAmmo(true);
    }
}

void DeckMenu::UpdateNoclip(const SPad& p_Pad, float p_RealDelta) {
    if (!m_Noclip || m_MenuOpen || m_FreeCam)
        return;

    auto* s_Spatial = PlayerSpatial(SDK()->GetLocalPlayer());
    const auto s_Camera = Functions::GetCurrentCamera->Call();

    if (!s_Spatial || !s_Camera)
        return;

    const auto s_CameraTrans = s_Camera->GetObjectToWorldMatrix();
    const float s_Speed = (p_Pad.Buttons & c_L3) ? 20.f : 5.f; // meters per second

    const float s_Forward = StickAxis(p_Pad.LeftY);
    const float s_Right = StickAxis(p_Pad.LeftX);

    // Camera looks down its -Up axis in Glacier.
    m_NoclipPosition.Trans += s_CameraTrans.Up * (-s_Forward * s_Speed * p_RealDelta);
    m_NoclipPosition.Trans += s_CameraTrans.Right * (s_Right * s_Speed * p_RealDelta);

    s_Spatial->SetObjectToWorldMatrixFromEditor(m_NoclipPosition);
}

// ---------------------------------------------------------------------------
// One-shot actions
// ---------------------------------------------------------------------------

void DeckMenu::StealNearestOutfit() {
    auto s_Hitman = SDK()->GetLocalPlayer();
    auto* s_HitmanSpatial = PlayerSpatial(s_Hitman);

    if (!s_HitmanSpatial || !Globals::ActorManager)
        return;

    ZActor* s_Nearest = nullptr;
    float s_NearestDistance = 5.f; // only NPCs within 5 m

    for (int i = 0; i < c_MaxActors; ++i) {
        // Every NPC slot in the level (the old loop stopped at an ID counter and missed some).
        ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

        if (!s_Actor)
            continue;

        ZEntityRef s_Ref;
        s_Actor->GetID(s_Ref);
        auto* s_ActorSpatial = s_Ref.QueryInterface<ZSpatialEntity>();

        if (!s_ActorSpatial)
            continue;

        const SVector3 s_Offset = s_ActorSpatial->m_mTransform.Trans - s_HitmanSpatial->m_mTransform.Trans;
        const float s_Distance = std::sqrt(s_Offset.x * s_Offset.x + s_Offset.y * s_Offset.y + s_Offset.z * s_Offset.z);

        if (s_Distance < s_NearestDistance) {
            s_NearestDistance = s_Distance;
            s_Nearest = s_Actor;
        }
    }

    if (!s_Nearest || !s_Nearest->m_rOutfit) {
        Toast("No NPC close enough - stand next to one");
        return;
    }

    Functions::ZHitman5_SetOutfit->Call(
        s_Hitman.m_pInterfaceRef, s_Nearest->m_rOutfit, s_Nearest->m_nOutfitCharset,
        s_Nearest->m_nOutfitVariation, false, false
    );

    Toast("Outfit taken");
}

bool DeckMenu::IsConsumable(const ZHM5Item* p_Item) {
    std::string s_Name;

    if (const auto* s_Desc = p_Item->m_pItemConfigDescriptor) {
        if (auto it = m_ItemNamesById.find(s_Desc->m_ItemID); it != m_ItemNamesById.end())
            s_Name = it->second;

        s_Name += "|" + std::string(s_Desc->m_sTitle.c_str(), s_Desc->m_sTitle.size());
    }

    std::ranges::transform(s_Name, s_Name.begin(), [](unsigned char c) { return std::tolower(c); });

    static const char* c_Words[] = {
        "glass", "wine", "champagne", "cocktail", "martini", "drink", "cup", "mug", "coffee", "espresso", "teacup", "teapot",
        "beer", "whisk", "vodka", "sake", "juice", "milk", "soda", "lemonade", "smoothie", "goblet",
        "food", "plate", "dish", "bowl", "cake", "soup", "sushi", "burger", "sandwich", "salad", "pizza",
        "snack", "dessert", "meal", "pastry", "noodle", "rice", "bread", "dinner", "lunch", "breakfast",
        "canape", "pudding", "chocolate", "tray", "consumable"
    };

    // Bottles are weapons (throw / hit with them), so they still come along.
    if (s_Name.find("bottle") != std::string::npos)
        return false;

    for (const char* w : c_Words)
        if (s_Name.find(w) != std::string::npos)
            return true;

    return false;
}

void DeckMenu::TeleportItemsToPlayer() {
    auto* s_HitmanSpatial = PlayerSpatial(SDK()->GetLocalPlayer());

    if (!s_HitmanSpatial || !Globals::HM5ActionManager)
        return;

    if (m_ItemNamesById.empty())
        LoadItemList();

    int s_Moved = 0, s_Skipped = 0;

    for (size_t i = 0; i < Globals::HM5ActionManager->m_Actions.size(); ++i) {
        const ZHM5Action* s_Action = Globals::HM5ActionManager->m_Actions[i];

        if (!s_Action || s_Action->m_eActionType != EActionType::AT_PICKUP)
            continue;

        const ZHM5Item* s_Item = s_Action->m_Object.QueryInterface<ZHM5Item>();

        if (!s_Item || !s_Item->m_rGeomentity.m_pInterfaceRef)
            continue;

        // Leave drinks, food and other things you'd poison where they are.
        if (IsConsumable(s_Item)) {
            ++s_Skipped;
            continue;
        }

        s_Item->m_rGeomentity.m_pInterfaceRef->SetObjectToWorldMatrixFromEditor(
            s_HitmanSpatial->GetObjectToWorldMatrix()
        );
        ++s_Moved;
    }

    Toast("Brought " + std::to_string(s_Moved) + " items to you" +
        (s_Skipped ? " (left " + std::to_string(s_Skipped) + " drinks/food)" : std::string()));
}

void DeckMenu::TeleportNpcsToPlayer() {
    auto* s_HitmanSpatial = PlayerSpatial(SDK()->GetLocalPlayer());

    if (!s_HitmanSpatial || !Globals::ActorManager)
        return;

    const SMatrix s_Me = s_HitmanSpatial->GetObjectToWorldMatrix();
    int s_Moved = 0;

    // Stand them in rings around 47 (not on top of him, which the game pushes back out),
    // each one turned to face him.
    int s_Ring = 0, s_Slot = 0;

    for (int i = 0; i < c_MaxActors; ++i) {
        // Every NPC slot in the level (the old loop stopped at an ID counter and missed some).
        ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

        if (!IsPresent(s_Actor) || !s_Actor->IsAlive() || s_Actor->IsPacified())
            continue;

        ZEntityRef s_Ref;
        s_Actor->GetID(s_Ref);
        auto* s_ActorSpatial = s_Ref.QueryInterface<ZSpatialEntity>();

        if (!s_ActorSpatial)
            continue;

        const int s_SlotsInRing = 8 + 6 * s_Ring;
        const float s_Radius = 2.0f + 1.2f * s_Ring;
        const float s_Angle = (6.2831853f * s_Slot) / s_SlotsInRing + 0.35f * s_Ring;
        const float c = std::cos(s_Angle), sn = std::sin(s_Angle);

        SMatrix s_Transform = s_Me;
        s_Transform.Trans.x += c * s_Radius;
        s_Transform.Trans.y += sn * s_Radius;

        // Face 47: forward (YAxis) points back toward the centre, Z stays up.
        s_Transform.YAxis = float4(-c, -sn, 0.f, 0.f);
        s_Transform.XAxis = float4(-sn, c, 0.f, 0.f);
        s_Transform.ZAxis = float4(0.f, 0.f, 1.f, 0.f);

        s_ActorSpatial->SetObjectToWorldMatrixFromEditor(s_Transform);
        ++s_Moved;

        if (++s_Slot >= s_SlotsInRing) {
            s_Slot = 0;
            ++s_Ring;
        }
    }

    Toast(s_Moved == 0 ? std::string("No NPCs to bring") : "Brought " + std::to_string(s_Moved) + " NPCs to you");
}

bool DeckMenu::GetSpawnTransform(SMatrix& p_Out, float p_Distance) {
    auto* s_HitmanSpatial = PlayerSpatial(SDK()->GetLocalPlayer());

    if (!s_HitmanSpatial)
        return false;

    p_Out = s_HitmanSpatial->GetObjectToWorldMatrix();

    // Put it in front of where the camera is looking, on the same height as 47.
    if (const auto s_Camera = Functions::GetCurrentCamera->Call()) {
        const auto s_Cam = s_Camera->GetObjectToWorldMatrix();
        float4 s_Dir = s_Cam.Up * -1.f;
        s_Dir.z = 0.f;
        const float s_Len = std::sqrt(s_Dir.x * s_Dir.x + s_Dir.y * s_Dir.y);

        if (s_Len > 0.01f)
            p_Out.Trans = p_Out.Trans + s_Dir * (p_Distance / s_Len);
    }

    return true;
}

std::vector<std::pair<ZEntityRef, std::string>> DeckMenu::NamedNpcs() {
    // Mission NPCs: targets first, then other named characters. Crowd/generic NPCs are skipped
    // unless the level has no named ones at all.
    std::vector<std::pair<ZEntityRef, std::string>> s_Targets, s_Named, s_Others;

    if (!Globals::ActorManager)
        return {};

    for (int i = 0; i < c_MaxActors; ++i) {
        // Every NPC slot in the level (the old loop stopped at an ID counter and missed some).
        ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

        if (!IsPresent(s_Actor) || s_Actor->m_sActorName.IsEmpty())
            continue;

        ZEntityRef s_Ref;
        s_Actor->GetID(s_Ref);
        std::string s_Name(s_Actor->m_sActorName.c_str(), s_Actor->m_sActorName.size());

        if (s_Name == "Deck Menu NPC")
            continue;

        if (s_Actor->m_bContractTarget || s_Actor->m_bContractTargetHidden)
            s_Targets.emplace_back(s_Ref, s_Name);
        else if (s_Actor->m_bIsNamedNPC)
            s_Named.emplace_back(s_Ref, s_Name);
        else
            s_Others.emplace_back(s_Ref, s_Name);
    }

    auto ByName = [](const auto& a, const auto& b) { return a.second < b.second; };
    std::ranges::sort(s_Targets, ByName);
    std::ranges::sort(s_Named, ByName);
    std::ranges::sort(s_Others, ByName);

    s_Targets.insert(s_Targets.end(), s_Named.begin(), s_Named.end());

    if (s_Targets.empty())
        return s_Others;

    return s_Targets;
}

void DeckMenu::CycleNpcPick(int p_Direction) {
    const auto s_Npcs = NamedNpcs();
    std::string s_Current;

    {
        std::scoped_lock s_Lock(m_ToastMutex);
        s_Current = m_NpcPickName;
    }

    std::string s_New;

    if (!s_Npcs.empty()) {
        int s_Index = -1;

        for (int i = 0; i < static_cast<int>(s_Npcs.size()); ++i)
            if (s_Npcs[i].second == s_Current) { s_Index = i; break; }

        const int n = static_cast<int>(s_Npcs.size());

        if (s_Index < 0)
            s_Index = 0;
        else
            s_Index = (s_Index + p_Direction + n) % n;

        s_New = s_Npcs[s_Index].second;
    }

    std::scoped_lock s_Lock(m_ToastMutex);
    m_NpcPickName = s_New;
}

ZActor* DeckMenu::PickedNpc(std::string* p_NameOut) {
    std::string s_Pick;

    {
        std::scoped_lock s_Lock(m_ToastMutex);
        s_Pick = m_NpcPickName;
    }

    for (const auto& [s_Ref, s_Name] : NamedNpcs()) {
        if (s_Name == s_Pick) {
            if (p_NameOut)
                *p_NameOut = s_Name;

            return s_Ref.QueryInterface<ZActor>();
        }
    }

    CycleNpcPick(0);
    Toast("Pick an NPC first (D-pad Left / Right on NPC)");
    return nullptr;
}

void DeckMenu::MoveNpcToPlayer() {
    std::string s_Name;
    ZActor* s_Actor = PickedNpc(&s_Name);

    if (!s_Actor)
        return;

    ZEntityRef s_Ref;
    s_Actor->GetID(s_Ref);
    auto* s_Spatial = s_Ref.QueryInterface<ZSpatialEntity>();
    SMatrix s_Transform;

    if (!s_Spatial || !GetSpawnTransform(s_Transform, 2.f))
        return;

    // Turn them around so they face 47.
    s_Transform.XAxis = s_Transform.XAxis * -1.f;
    s_Transform.YAxis = s_Transform.YAxis * -1.f;
    s_Spatial->SetObjectToWorldMatrixFromEditor(s_Transform);

    Toast("Moved " + s_Name + " to you");
}

void DeckMenu::TeleportToNpc() {
    std::string s_Name;
    ZActor* s_Actor = PickedNpc(&s_Name);
    auto* s_HitmanSpatial = PlayerSpatial(SDK()->GetLocalPlayer());

    if (!s_Actor || !s_HitmanSpatial)
        return;

    ZEntityRef s_Ref;
    s_Actor->GetID(s_Ref);
    auto* s_NpcSpatial = s_Ref.QueryInterface<ZSpatialEntity>();

    if (!s_NpcSpatial)
        return;

    // Land 1.5 m from them, on the side we're coming from.
    SMatrix s_Me = s_HitmanSpatial->GetObjectToWorldMatrix();
    const SMatrix s_Them = s_NpcSpatial->GetObjectToWorldMatrix();
    float4 s_Dir = s_Me.Trans - s_Them.Trans;
    s_Dir.z = 0.f;
    const float s_Len = std::sqrt(s_Dir.x * s_Dir.x + s_Dir.y * s_Dir.y);

    s_Me.Trans = s_Them.Trans;

    if (s_Len > 0.01f)
        s_Me.Trans = s_Me.Trans + s_Dir * (1.5f / s_Len);

    s_HitmanSpatial->SetObjectToWorldMatrixFromEditor(s_Me);

    if (m_Noclip)
        m_NoclipPosition = s_Me;

    Toast("Went to " + s_Name);
}

void DeckMenu::KillNpc(bool p_Revive) {
    std::string s_Name;
    ZActor* s_Actor = PickedNpc(&s_Name);

    if (!s_Actor)
        return;

    if (p_Revive) {
        if (s_Actor->IsAlive() && !s_Actor->IsPacified()) {
            Toast(s_Name + " is already alive");
            return;
        }

        Functions::ZActor_ReviveActor->Call(s_Actor);
        Toast("Revived " + s_Name);
        return;
    }

    if (s_Actor->IsDead()) {
        Toast(s_Name + " is already dead");
        return;
    }

    TEntityRef<IItem> s_Item;
    TEntityRef<ZSetpieceEntity> s_Setpiece;
    Functions::ZActor_KillActor->Call(
        s_Actor, s_Item, s_Setpiece, EDamageEvent::eDE_UNDEFINED, EDeathBehavior::eDB_IMPACT_ANIM
    );
    Toast("Killed " + s_Name);
}

namespace {
    // Friendly category names, in the order they're shown.
    const std::vector<std::pair<const char*, std::vector<const char*>>> c_ItemCategories = {
        { "Melee", { "melee" } },
        { "Pistols", { "pistol" } },
        { "SMGs", { "smg" } },
        { "Assault rifles", { "assaultrifle" } },
        { "Shotguns", { "shotgun" } },
        { "Sniper rifles", { "sniperrifle" } },
        { "Explosives", { "explosive", "explosives" } },
        { "Poisons", { "poison" } },
        { "Tools", { "tool", "tools" } },
        { "Distractions", { "distraction", "distractions" } },
        { "Keys & keycards", { "key", "keys", "keycard" } },
        { "Mission items", { "questitem", "quest" } },
        { "Containers", { "container", "suitcase" } },
    };

    int CategoryFor(const std::string& p_Icon) {
        std::string s_Key;

        for (char c : p_Icon)
            if (std::isalnum(static_cast<unsigned char>(c)))
                s_Key += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        for (int i = 0; i < static_cast<int>(c_ItemCategories.size()); ++i)
            for (const char* s_Match : c_ItemCategories[i].second)
                if (s_Key == s_Match)
                    return i;

        return static_cast<int>(c_ItemCategories.size()); // "Other"
    }

    std::string StrOf(const ZDynamicObject& p_Value) {
        if (auto* s_Str = p_Value.As<ZString>())
            return std::string(s_Str->c_str(), s_Str->size());

        return {};
    }
}

void DeckMenu::KillEveryone() {
    if (!Globals::ActorManager)
        return;

    int s_Killed = 0;

    for (int i = 0; i < c_MaxActors; ++i) {
        // Every NPC slot in the level (the old loop stopped at an ID counter and missed some).
        ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

        if (!IsPresent(s_Actor) || s_Actor->IsDead())
            continue;

        TEntityRef<IItem> s_Item;
        TEntityRef<ZSetpieceEntity> s_Setpiece;
        Functions::ZActor_KillActor->Call(
            s_Actor, s_Item, s_Setpiece, EDamageEvent::eDE_UNDEFINED, EDeathBehavior::eDB_IMPACT_ANIM
        );
        ++s_Killed;
    }

    Toast(s_Killed == 0 ? std::string("Nobody left to kill") : "Killed " + std::to_string(s_Killed) + " NPCs");
}

void DeckMenu::LoadItemList() {
    m_Items.clear();
    m_ItemNamesById.clear();
    m_Categories.clear();
    m_CategoryItems.clear();

    TResourcePtr<ZTemplateEntityFactory> s_Repo;
    Globals::ResourceManager->GetResourcePtr(s_Repo, ResId<"[assembly:/repository/pro.repo].pc_repo">, 0);

    if (!s_Repo || s_Repo.GetResourceInfo().status != RESOURCE_STATUS_VALID)
        return;

    const auto* s_Data = static_cast<THashMap<ZRepositoryID, ZDynamicObject, TDefaultHashMapPolicy<ZRepositoryID>>*>(
        s_Repo.GetResourceData()
    );

    std::unordered_map<std::string, size_t> s_IndexByName;

    for (const auto& [s_RepoId, s_Object] : *s_Data) {
        auto* s_Entries = s_Object.As<TArray<SDynamicObjectKeyValuePair>>();

        if (!s_Entries)
            continue;

        std::string s_Id, s_Title, s_CommonName, s_Name, s_Icon, s_Type;
        bool s_IsItem = false;
        bool s_Freelancer = false;

        for (auto& s_Entry : *s_Entries) {
            {
                // Freelancer gear carries extra data (rarity etc.) that story-only items don't.
                std::string s_Key(s_Entry.sKey.c_str(), s_Entry.sKey.size());
                std::ranges::transform(s_Key, s_Key.begin(), [](unsigned char c) { return std::tolower(c); });

                if (s_Key.find("rarity") != std::string::npos || s_Key.find("evergreen") != std::string::npos)
                    s_Freelancer = true;
            }

            if (s_Entry.sKey == "ID_") s_Id = StrOf(s_Entry.value);
            else if (s_Entry.sKey == "Title") s_Title = StrOf(s_Entry.value);
            else if (s_Entry.sKey == "CommonName") s_CommonName = StrOf(s_Entry.value);
            else if (s_Entry.sKey == "Name") s_Name = StrOf(s_Entry.value);
            else if (s_Entry.sKey == "InventoryCategoryIcon") s_Icon = StrOf(s_Entry.value);
            else if (s_Entry.sKey == "ItemType") { s_IsItem = true; s_Type = StrOf(s_Entry.value); }
        }

        if (!s_IsItem || s_Id.empty() || (s_Title.empty() && s_CommonName.empty() && s_Name.empty()))
            continue;

        const std::string s_Display = ReadableName({ s_Title, s_CommonName, s_Name }, "");

        if (s_Display.empty())
            continue;

        // Skip localisation keys.
        if (s_Display.starts_with("UI_"))
            continue;

        // Tidy the name: underscores to spaces, collapse runs of spaces, trim.
        std::string s_Clean;

        for (char c : s_Display) {
            const char d = c == '_' ? ' ' : c;

            if (d == ' ' && (s_Clean.empty() || s_Clean.back() == ' '))
                continue;

            s_Clean += d;
        }

        while (!s_Clean.empty() && s_Clean.back() == ' ')
            s_Clean.pop_back();

        {
            std::string s_Lower = s_Clean;
            std::ranges::transform(s_Lower, s_Lower.begin(), [](unsigned char c) { return std::tolower(c); });
            m_ItemNamesById[ZRepositoryID(ZString(s_Id))] = s_Lower + "|" + s_Icon;
        }

        if (s_Clean.empty())
            continue;

        // Same name seen before: it's another version of that item. Keep the story version's ID.
        if (auto it = s_IndexByName.find(s_Clean); it != s_IndexByName.end()) {
            SItem& s_Existing = m_Items[it->second];

            // Prefer the story version: it's the one that works everywhere.
            if (!s_Freelancer && !s_Existing.HasStandard) {
                s_Existing.HasStandard = true;
                s_Existing.Id = ZRepositoryID(ZString(s_Id));
            }

            continue;
        }

        int s_Category = CategoryFor(s_Icon);

        // Fall back to the item type (e.g. "eItemPistol") when there's no category icon.
        if (s_Category == static_cast<int>(c_ItemCategories.size()) && s_Type.size() > 5)
            s_Category = CategoryFor(s_Type.substr(5));

        {
            const ZRepositoryID s_ThisId { ZString(s_Id) };
            SItem s_New { s_ThisId, s_Clean, s_Category, !s_Freelancer };

            s_IndexByName[s_Clean] = m_Items.size();
            m_Items.push_back(s_New);
        }
    }

    std::ranges::sort(m_Items, [](const SItem& a, const SItem& b) {
        std::string x = a.Name, y = b.Name;
        std::ranges::transform(x, x.begin(), [](unsigned char c) { return std::tolower(c); });
        std::ranges::transform(y, y.begin(), [](unsigned char c) { return std::tolower(c); });
        return x < y;
    });

    // Only list categories that have something in them, in the fixed order above, "Other" last.
    for (int c = 0; c <= static_cast<int>(c_ItemCategories.size()); ++c) {
        const bool s_Used = std::ranges::any_of(m_Items, [c](const SItem& i) { return i.Category == c; });

        if (s_Used)
            m_Categories.push_back(c < static_cast<int>(c_ItemCategories.size()) ? c_ItemCategories[c].first : "Other");
    }

    m_CategoryIndex = 0;
    m_ItemIndex = 0;
}

std::unordered_set<std::string> DeckMenu::LevelItemNames() {
    std::unordered_set<std::string> s_Names;

    auto Add = [&](const ZHM5Item* p_Item) {
        if (!p_Item || !p_Item->m_pItemConfigDescriptor)
            return;

        if (auto it = m_ItemNamesById.find(p_Item->m_pItemConfigDescriptor->m_ItemID); it != m_ItemNamesById.end())
            s_Names.insert(it->second.substr(0, it->second.find('|')));
    };

    // Items lying around the map.
    if (Globals::HM5ActionManager) {
        for (size_t i = 0; i < Globals::HM5ActionManager->m_Actions.size(); ++i) {
            const ZHM5Action* s_Action = Globals::HM5ActionManager->m_Actions[i];

            if (s_Action && s_Action->m_eActionType == EActionType::AT_PICKUP)
                Add(s_Action->m_Object.QueryInterface<ZHM5Item>());
        }
    }

    // Items NPCs are carrying (that's where most keycards are).
    if (Globals::ActorManager) {
        for (int i = 0; i < c_MaxActors; ++i) {
            // Every NPC slot in the level (the old loop stopped at an ID counter and missed some).
            ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

            if (!s_Actor || !s_Actor->m_pInventoryHandler)
                continue;

            for (const auto& s_Item : s_Actor->m_pInventoryHandler->m_aInventory)
                if (s_Item)
                    Add(static_cast<ZHM5Item*>(s_Item.m_pInterfaceRef));
        }
    }

    return s_Names;
}

void DeckMenu::CycleCategoryPick(int p_Step) {
    if (m_Items.empty())
        LoadItemList();

    std::string s_CategoryName;

    if (!m_Categories.empty()) {
        const int n = static_cast<int>(m_Categories.size());
        m_CategoryIndex = ((m_CategoryIndex + p_Step) % n + n) % n;
        s_CategoryName = m_Categories[m_CategoryIndex];

        // Rebuild the item list for this category.
        int s_CategoryId = static_cast<int>(c_ItemCategories.size());

        for (int i = 0; i < static_cast<int>(c_ItemCategories.size()); ++i)
            if (s_CategoryName == c_ItemCategories[i].first)
                s_CategoryId = i;

        m_CategoryItems.clear();

        // Keys/keycards and mission items only matter in the map they belong to, so for those two
        // categories only list the ones that are actually in this level (lying around or carried).
        const bool s_MapOnly = s_CategoryName == "Keys & keycards" || s_CategoryName == "Mission items";
        std::unordered_set<std::string> s_InLevel;

        if (s_MapOnly)
            s_InLevel = LevelItemNames();

        for (int i = 0; i < static_cast<int>(m_Items.size()); ++i) {
            if (m_Items[i].Category != s_CategoryId)
                continue;

            if (s_MapOnly) {
                std::string s_Lower = m_Items[i].Name;
                std::ranges::transform(s_Lower, s_Lower.begin(), [](unsigned char c) { return std::tolower(c); });

                if (!s_InLevel.contains(s_Lower))
                    continue;
            }

            m_CategoryItems.push_back(i);
        }

        if (p_Step != 0)
            m_ItemIndex = 0;
    }

    {
        std::scoped_lock s_Lock(m_ToastMutex);
        m_CategoryPickName = s_CategoryName;
    }

    CycleItemPick(0);
}

void DeckMenu::CycleItemPick(int p_Step) {
    // First use: load the item list and build the current category (which calls back in here).
    if (m_Items.empty()) {
        LoadItemList();

        if (!m_Items.empty()) {
            CycleCategoryPick(0);
            return;
        }
    }

    std::string s_Name = "none in this map";

    if (!m_CategoryItems.empty()) {
        const int n = static_cast<int>(m_CategoryItems.size());
        m_ItemIndex = ((m_ItemIndex + p_Step) % n + n) % n;
        s_Name = m_Items[m_CategoryItems[m_ItemIndex]].Name;
    }

    std::scoped_lock s_Lock(m_ToastMutex);
    m_ItemPickName = s_Name;
}

void DeckMenu::GivePickedItem() {
    auto s_Hitman = SDK()->GetLocalPlayer();

    if (m_CategoryItems.empty())
        CycleItemPick(0);

    if (!s_Hitman || m_CategoryItems.empty()) {
        Toast("None of these in this map");
        return;
    }

    const auto s_Character = s_Hitman.m_pInterfaceRef->m_pCharacter.m_pInterfaceRef;
    const auto s_Controllers = &s_Character->m_rSubcontrollerContainer.m_pInterfaceRef->m_aReferencedControllers;
    const auto s_Inventory = static_cast<ZCharacterSubcontrollerInventory*>((*s_Controllers)[6].m_pInterfaceRef);

    const SItem& s_Item = m_Items[m_CategoryItems[m_ItemIndex]];
    Functions::ZCharacterSubcontrollerInventory_CreateItem->Call(
        s_Inventory, s_Item.Id, "", {}, ZCharacterSubcontrollerInventory::ECreateItemType::ECIT_ContractItem
    );

    Toast("Added " + s_Item.Name);
}

namespace {
    // Turn an outfit kit into the name the game shows when you pick it up ("Bellhop", "Guard").
    // The kit's title is used when it's a real name; otherwise the internal name is cleaned up
    // (e.g. "Outfit_BKK_Bellboy_M" -> "Bellboy").
    std::string OutfitDisplayName(const ZGlobalOutfitKit* p_Kit) {
        const std::string s_Title(p_Kit->m_sTitle.c_str(), p_Kit->m_sTitle.size());
        const std::string s_Common(p_Kit->m_sCommonName.c_str(), p_Kit->m_sCommonName.size());
        return ReadableName({ s_Title, s_Common }, "Outfit");
    }
}

void DeckMenu::LoadOutfitList() {
    // Only disguises that exist in this mission (worn by someone here), plus what 47 came in.
    // Outfits from other missions aren't loaded, which is why picking them did nothing.
    m_Outfits.clear();
    std::unordered_set<std::string> s_Seen;

    if (m_StartOutfit.Kit) {
        SOutfit s_Start = m_StartOutfit;
        s_Start.Name = s_Start.Name + " (start)";
        m_Outfits.push_back(s_Start);
        s_Seen.insert(m_StartOutfit.Name);
    }

    std::vector<SOutfit> s_Found;
    std::unordered_set<std::string> s_SeenKits;

    if (Globals::ActorManager) {
        for (int i = 0; i < c_MaxActors; ++i) {
            // Every NPC slot in the level (the old loop stopped at an ID counter and missed some).
            ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

            if (!IsPresent(s_Actor) || !s_Actor->m_rOutfit || !s_Actor->m_rOutfit.m_pInterfaceRef)
                continue;

            // One entry per outfit kit; two different kits with the same display name get numbered.
            const std::string s_KitKey = std::to_string(reinterpret_cast<uintptr_t>(s_Actor->m_rOutfit.m_pInterfaceRef));

            if (!s_SeenKits.insert(s_KitKey).second || s_Actor->m_rOutfit.m_pInterfaceRef == m_StartOutfit.Kit.m_pInterfaceRef)
                continue;

            std::string s_Name = OutfitDisplayName(s_Actor->m_rOutfit.m_pInterfaceRef);

            for (int n = 2; !s_Seen.insert(s_Name).second; ++n)
                s_Name = OutfitDisplayName(s_Actor->m_rOutfit.m_pInterfaceRef) + " " + std::to_string(n);

            s_Found.push_back({ s_Actor->m_rOutfit, s_Actor->m_nOutfitCharset, s_Actor->m_nOutfitVariation, s_Name });
        }
    }

    std::ranges::sort(s_Found, [](const SOutfit& a, const SOutfit& b) { return a.Name < b.Name; });
    m_Outfits.insert(m_Outfits.end(), s_Found.begin(), s_Found.end());
    m_OutfitIndex = 0;
}

void DeckMenu::CycleOutfitPick(int p_Step) {
    if (m_Outfits.empty() || p_Step == 0)
        LoadOutfitList(); // refresh: NPCs (and their outfits) come and go

    std::string s_Name;

    if (!m_Outfits.empty()) {
        const int n = static_cast<int>(m_Outfits.size());
        m_OutfitIndex = ((m_OutfitIndex + p_Step) % n + n) % n;
        s_Name = m_Outfits[m_OutfitIndex].Name;
    }

    std::scoped_lock s_Lock(m_ToastMutex);
    m_OutfitPickName = s_Name;
}

void DeckMenu::WearPickedOutfit() {
    auto s_Hitman = SDK()->GetLocalPlayer();

    if (m_Outfits.empty())
        CycleOutfitPick(0);

    if (!s_Hitman || m_Outfits.empty()) {
        Toast("No outfits available here");
        return;
    }

    const SOutfit& s_Outfit = m_Outfits[m_OutfitIndex];
    Functions::ZHitman5_SetOutfit->Call(
        s_Hitman.m_pInterfaceRef, s_Outfit.Kit, s_Outfit.Charset, s_Outfit.Variation, false, false
    );
    Toast("Now wearing " + s_Outfit.Name);
}

void DeckMenu::SpawnNpc() {
    if (!Globals::Hitman5Module || !Globals::Hitman5Module->m_pEntitySceneContext ||
        !Globals::Hitman5Module->m_pEntitySceneContext->m_pScene || !Globals::ActorManager) {
        Toast("Load into a level first");
        return;
    }

    // Copy the outfit of a random NPC already in the level so the outfit is loaded.
    std::vector<ZActor*> s_Candidates;

    for (int i = 0; i < c_MaxActors; ++i) {
        // Every NPC slot in the level (the old loop stopped at an ID counter and missed some).
        ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

        if (s_Actor && s_Actor->IsAlive() && s_Actor->m_rOutfit)
            s_Candidates.push_back(s_Actor);
    }

    if (s_Candidates.empty()) {
        Toast("No NPCs in this level to copy");
        return;
    }

    ZActor* s_Source = s_Candidates[static_cast<size_t>(GetTickCount64()) % s_Candidates.size()];

    TResourcePtr<ZTemplateEntityFactory> s_Factory;
    Globals::ResourceManager->GetResourcePtr(
        s_Factory, ResId<"[assembly:/templates/gameplay/ai2/actors.template?/npcactor.entitytemplate].pc_entitytype">, 0
    );

    if (!s_Factory) {
        Toast("Can't spawn NPCs in this level");
        return;
    }

    ZEntityRef s_NewEntity;
    SExternalReferences s_ExternalRefs;
    Functions::ZEntityManager_NewEntity->Call(
        Globals::EntityManager, s_NewEntity, "", s_Factory,
        Globals::Hitman5Module->m_pEntitySceneContext->m_pScene.m_entityRef, s_ExternalRefs, -1
    );

    ZActor* s_Actor = s_NewEntity ? s_NewEntity.QueryInterface<ZActor>() : nullptr;

    if (!s_Actor) {
        Toast("NPC spawn failed");
        return;
    }

    s_Actor->m_sActorName = "Deck Menu NPC";
    s_Actor->m_bStartEnabled = true;
    s_Actor->m_nOutfitCharset = s_Source->m_nOutfitCharset;
    s_Actor->m_nOutfitVariation = s_Source->m_nOutfitVariation;
    s_Actor->m_OutfitRepositoryID = s_Source->m_OutfitRepositoryID;
    s_Actor->m_eRequiredVoiceVariation = EActorVoiceVariation::eAVV_Undefined;
    s_Actor->Activate(0);

    SMatrix s_Transform;

    if (GetSpawnTransform(s_Transform, 2.f)) {
        if (auto* s_Spatial = s_NewEntity.QueryInterface<ZSpatialEntity>())
            s_Spatial->SetObjectToWorldMatrixFromEditor(s_Transform);
    }

    Functions::ZActor_SetOutfit->Call(
        s_Actor, s_Source->m_rOutfit, s_Source->m_nOutfitCharset, s_Source->m_nOutfitVariation, false
    );

    Toast("NPC spawned");
}

void DeckMenu::HideBodies() {
    if (!Globals::ActorManager)
        return;

    int s_Hidden = 0;

    for (int i = 0; i < c_MaxActors; ++i) {
        // Every NPC slot in the level (the old loop stopped at an ID counter and missed some).
        ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

        if (!IsPresent(s_Actor) || (!s_Actor->IsDead() && !s_Actor->IsPacified()) || s_Actor->m_bBodyHidden)
            continue;

        ZEntityRef s_Ref;
        s_Actor->GetID(s_Ref);
        auto* s_Spatial = s_Ref.QueryInterface<ZSpatialEntity>();

        if (!s_Spatial)
            continue;

        // A body on the floor is a ragdoll, and ragdoll physics ignores moving the character,
        // which is why the old version left bodies where they were. Switch the ragdoll off
        // first, then move the body far under the level, stop drawing it and mark it hidden.
        Functions::ZHM5BaseCharacter_DeactivateRagdoll->Call(static_cast<ZHM5BaseCharacter*>(s_Actor));

        SMatrix s_Transform = s_Spatial->GetObjectToWorldMatrix();
        s_Transform.Trans.z -= 500.f;
        s_Spatial->SetObjectToWorldMatrixFromEditor(s_Transform);
        s_Spatial->m_bVisible = false;
        s_Actor->m_bBodyHidden = true;

        // Switch the NPC off entirely. Without this the game still "knows" there's a body where
        // they fell, and NPCs walking past react to the empty spot.
        s_Actor->RequestDisable();
        ++s_Hidden;
    }

    Toast(s_Hidden == 0 ? std::string("No bodies to hide") : "Hid " + std::to_string(s_Hidden) + " bodies");
}

bool DeckMenu::FindRepositoryItems(
    const std::vector<std::string>& p_Needles, std::vector<std::pair<ZRepositoryID, std::string>>& p_Out
) {
    TResourcePtr<ZTemplateEntityFactory> s_Repo;
    Globals::ResourceManager->GetResourcePtr(s_Repo, ResId<"[assembly:/repository/pro.repo].pc_repo">, 0);

    if (!s_Repo || s_Repo.GetResourceInfo().status != RESOURCE_STATUS_VALID)
        return false;

    auto Simplify = [](const ZString& p_Str) {
        std::string s_Out;

        for (char c : std::string_view(p_Str.c_str(), p_Str.size()))
            if (std::isalnum(static_cast<unsigned char>(c)))
                s_Out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        return s_Out;
    };

    const auto* s_Data = static_cast<THashMap<ZRepositoryID, ZDynamicObject, TDefaultHashMapPolicy<ZRepositoryID>>*>(
        s_Repo.GetResourceData()
    );

    for (const auto& [s_RepoId, s_Object] : *s_Data) {
        auto* s_Entries = s_Object.As<TArray<SDynamicObjectKeyValuePair>>();

        if (!s_Entries)
            continue;

        ZString s_Id;
        std::string s_Names;
        bool s_IsItem = false;

        for (auto& s_Entry : *s_Entries) {
            auto* s_Str = s_Entry.value.As<ZString>();

            if (s_Entry.sKey == "ID_" && s_Str)
                s_Id = *s_Str;
            else if ((s_Entry.sKey == "Title" || s_Entry.sKey == "CommonName" || s_Entry.sKey == "Name") && s_Str)
                s_Names += Simplify(*s_Str) + "|";
            else if (s_Entry.sKey == "ItemType")
                s_IsItem = true;
        }

        if (!s_IsItem || s_Id.IsEmpty())
            continue;

        for (const auto& s_Needle : p_Needles) {
            if (s_Names.find(s_Needle) != std::string::npos) {
                p_Out.emplace_back(ZRepositoryID(s_Id), s_Needle);
                break;
            }
        }
    }

    return true;
}

void DeckMenu::GiveDoorTools() {
    auto s_Hitman = SDK()->GetLocalPlayer();

    if (!s_Hitman) {
        Toast("Load into a level first");
        return;
    }

    std::vector<std::pair<ZRepositoryID, std::string>> s_Found;

    if (!FindRepositoryItems({ "electronickeyhacker", "keyhacker", "lockpick" }, s_Found) || s_Found.empty()) {
        Toast("Couldn't find the key hacker in this level");
        return;
    }

    const auto s_Character = s_Hitman.m_pInterfaceRef->m_pCharacter.m_pInterfaceRef;
    const auto s_Controllers = &s_Character->m_rSubcontrollerContainer.m_pInterfaceRef->m_aReferencedControllers;
    const auto s_Inventory = static_cast<ZCharacterSubcontrollerInventory*>((*s_Controllers)[6].m_pInterfaceRef);

    // One of each kind is enough (the repository has several versions of each tool).
    bool s_GotHacker = false, s_GotLockpick = false;

    for (const auto& [s_Id, s_Kind] : s_Found) {
        const bool s_IsHacker = s_Kind != "lockpick";

        if ((s_IsHacker && s_GotHacker) || (!s_IsHacker && s_GotLockpick))
            continue;

        Functions::ZCharacterSubcontrollerInventory_CreateItem->Call(
            s_Inventory, s_Id, "", {}, ZCharacterSubcontrollerInventory::ECreateItemType::ECIT_ContractItem
        );

        (s_IsHacker ? s_GotHacker : s_GotLockpick) = true;
    }

    Toast(s_GotHacker && s_GotLockpick ? "Key hacker + lockpick added"
        : s_GotHacker ? "Key hacker added" : "Lockpick added");
}

void DeckMenu::Toast(const std::string& p_Text) {
    std::string s_Upper = p_Text;

    for (auto& c : s_Upper)
        c = static_cast<char>(toupper(static_cast<unsigned char>(c)));

    std::scoped_lock s_Lock(m_ToastMutex);
    m_ToastText = s_Upper;
    m_ToastTimeLeft = 4.f;
}

// ---------------------------------------------------------------------------
// Free camera (controller driven, works while the game is paused)
// ---------------------------------------------------------------------------

void DeckMenu::OnAlwaysUpdate(const SGameUpdateEvent& p_UpdateEvent) {
    if (!m_FreeCam && !m_WantFreeCam)
        return;

    const float s_RealDelta = std::min(static_cast<float>(p_UpdateEvent.m_RealTimeDelta.ToSeconds()), 0.1f);

    SPad s_Pad;
    ReadPad(s_Pad);
    const uint16_t s_Pressed = s_Pad.Buttons & ~m_FreeCamPrevButtons;
    m_FreeCamPrevButtons = s_Pad.Buttons;

    if (m_WantFreeCam) {
        // Wait until the button that chose it is released, so it isn't read as a camera command.
        if (s_Pad.Buttons != 0)
            return;

        m_WantFreeCam = false;
        EnableFreeCam();
        return;
    }

    UpdateFreeCam(s_Pad, s_Pressed, s_RealDelta);

    if (m_FreeCam)
        UpdateForge(s_Pad, s_Pressed, s_RealDelta, true);
}

void DeckMenu::EnableFreeCam() {
    if (!Globals::ApplicationEngineWin32 || !*Globals::ApplicationEngineWin32)
        return;

    auto& s_App = (*Globals::ApplicationEngineWin32)->m_pEngineAppCommon;

    if (!s_App.m_pFreeCamera01.m_pInterfaceRef)
        Functions::ZEngineAppCommon_CreateFreeCameraAndControl->Call(&s_App);

    if (!s_App.m_pFreeCamera01.m_pInterfaceRef) {
        Toast("Free camera not available here");
        return;
    }

    // We move the camera ourselves, so keep the engine's own keyboard/mouse controls off.
    if (s_App.m_pFreeCameraControl01.m_pInterfaceRef)
        s_App.m_pFreeCameraControl01.m_pInterfaceRef->SetActive(false);

    if (s_App.m_pFreeCameraControlEditorStyle01.m_pInterfaceRef)
        s_App.m_pFreeCameraControlEditorStyle01.m_pInterfaceRef->SetActive(false);

    const auto s_Current = Functions::GetCurrentCamera->Call();

    if (!s_Current)
        return;

    // Start exactly where the game camera is, looking the same way.
    const SMatrix s_Start = s_Current->GetObjectToWorldMatrix();
    const float4 s_Fwd = s_Start.ZAxis * -1.f;
    m_CamPos = s_Start.Trans;
    m_CamYaw = std::atan2(s_Fwd.y, s_Fwd.x);
    m_CamPitch = std::asin(std::clamp(s_Fwd.z, -1.f, 1.f));

    TEntityRef<IRenderDestinationEntity> s_RenderDest;
    Functions::ZCameraManager_GetActiveRenderDestinationEntity->Call(Globals::CameraManager, &s_RenderDest);

    if (!s_RenderDest.m_pInterfaceRef)
        return;

    m_OriginalCam = *s_RenderDest.m_pInterfaceRef->GetSource();
    s_App.m_pFreeCamera01.m_pInterfaceRef->SetObjectToWorldMatrixFromEditor(s_Start);
    s_RenderDest.m_pInterfaceRef->SetSource(&s_App.m_pFreeCamera01.m_entityRef);

    m_FreeCam = true;
    m_CamPausedGame = false;
    m_FreeCamPrevButtons = 0xFFFF;
    UpdateInputBlock();

    Toast(m_Forge ? "Free cam: Y grabs/drops objects, A pause, X move 47 here, B exit"
                  : "Free cam: sticks move/look, LT/RT down/up, A pause, X move 47 here, B exit");
}

void DeckMenu::DisableFreeCam() {
    TEntityRef<IRenderDestinationEntity> s_RenderDest;
    Functions::ZCameraManager_GetActiveRenderDestinationEntity->Call(Globals::CameraManager, &s_RenderDest);

    if (s_RenderDest.m_pInterfaceRef && m_OriginalCam)
        s_RenderDest.m_pInterfaceRef->SetSource(&m_OriginalCam);

    if (m_CamPausedGame && Globals::GameTimeManager)
        Globals::GameTimeManager->m_bPaused = false;

    m_CamPausedGame = false;
    m_FreeCam = false;
    m_OriginalCam = {};

    // Keep the game's controls off until B (the exit button) is let go.
    m_BlockGameInput = true;
    UpdateInputBlock();
}

void DeckMenu::UpdateFreeCam(const SPad& p_Pad, uint16_t p_Pressed, float p_RealDelta) {
    if (!m_FreeCam)
        return;

    if (p_Pressed & c_B) {
        DisableFreeCam();
        Toast("Free cam off");
        return;
    }

    if ((p_Pressed & c_A) && Globals::GameTimeManager) {
        m_CamPausedGame = !m_CamPausedGame;
        Globals::GameTimeManager->m_bPaused = m_CamPausedGame;
        Toast(m_CamPausedGame ? "World paused" : "World running");
    }

    // Look: right stick (with a little acceleration toward the edges).
    const float s_LookX = StickAxis(p_Pad.RightX), s_LookY = StickAxis(p_Pad.RightY);
    constexpr float c_LookSpeed = 2.2f; // radians per second at full tilt
    m_CamYaw -= s_LookX * std::fabs(s_LookX) * c_LookSpeed * p_RealDelta;
    m_CamPitch += s_LookY * std::fabs(s_LookY) * c_LookSpeed * p_RealDelta;
    m_CamPitch = std::clamp(m_CamPitch, -1.53f, 1.53f);

    const float cy = std::cos(m_CamYaw), sy = std::sin(m_CamYaw);
    const float cp = std::cos(m_CamPitch), sp = std::sin(m_CamPitch);
    const float4 s_Fwd(cp * cy, cp * sy, sp, 0.f);
    const float4 s_Right(sy, -cy, 0.f, 0.f);
    const float4 s_Up(-cy * sp, -sy * sp, cp, 0.f);

    // Move: left stick (forward/strafe), LT down, RT up, click left stick for speed.
    const float s_Speed = (p_Pad.Buttons & c_L3) ? 18.f : 5.f;
    const float s_Fw = StickAxis(p_Pad.LeftY), s_St = StickAxis(p_Pad.LeftX);
    const float s_Vert = p_Pad.RTValue - p_Pad.LTValue;

    m_CamPos = m_CamPos + s_Fwd * (s_Fw * s_Speed * p_RealDelta);
    m_CamPos = m_CamPos + s_Right * (s_St * s_Speed * p_RealDelta);
    m_CamPos.z += s_Vert * s_Speed * p_RealDelta;

    SMatrix s_Cam;
    s_Cam.XAxis = s_Right;
    s_Cam.YAxis = s_Up;
    s_Cam.ZAxis = s_Fwd * -1.f; // Glacier cameras look down -Z
    s_Cam.Trans = float4(m_CamPos.x, m_CamPos.y, m_CamPos.z, 1.f);

    auto& s_App = (*Globals::ApplicationEngineWin32)->m_pEngineAppCommon;

    if (s_App.m_pFreeCamera01.m_pInterfaceRef)
        s_App.m_pFreeCamera01.m_pInterfaceRef->SetObjectToWorldMatrixFromEditor(s_Cam);

    // X: put 47 where the camera is (on the same spot, facing the camera's direction).
    if (p_Pressed & c_X) {
        if (auto* s_Spatial = PlayerSpatial(SDK()->GetLocalPlayer())) {
            SMatrix s_Me = s_Spatial->GetObjectToWorldMatrix();
            s_Me.Trans = float4(m_CamPos.x, m_CamPos.y, m_CamPos.z - 1.6f, 1.f);
            s_Spatial->SetObjectToWorldMatrixFromEditor(s_Me);

            if (m_Noclip)
                m_NoclipPosition = s_Me;

            Toast("Moved 47 here");
        }
    }
}

// ---------------------------------------------------------------------------
// Props: spawn the picked item into the world in front of 47
// ---------------------------------------------------------------------------

void DeckMenu::SpawnPickedItemInWorld() {
    if (m_CategoryItems.empty())
        CycleItemPick(0);

    if (m_CategoryItems.empty()) {
        Toast("Pick an item first");
        return;
    }

    if (!Globals::Hitman5Module || !Globals::Hitman5Module->m_pEntitySceneContext ||
        !Globals::Hitman5Module->m_pEntitySceneContext->m_pScene) {
        Toast("Load into a level first");
        return;
    }

    const auto s_Scene = Globals::Hitman5Module->m_pEntitySceneContext->m_pScene;

    TResourcePtr<ZTemplateEntityFactory> s_SpawnerRes, s_KeyRes;
    Globals::ResourceManager->GetResourcePtr(s_SpawnerRes, ResId<"[modules:/zitemspawner.class].pc_entitytype">, 0);
    Globals::ResourceManager->GetResourcePtr(s_KeyRes, ResId<"[modules:/zitemrepositorykeyentity.class].pc_entitytype">, 0);

    if (!s_SpawnerRes || !s_KeyRes) {
        Toast("Can't spawn items in this level");
        return;
    }

    ZEntityRef s_Spawner, s_Key;
    SExternalReferences s_ExternalRefs;
    Functions::ZEntityManager_NewEntity->Call(Globals::EntityManager, s_Spawner, "", s_SpawnerRes, s_Scene.m_entityRef, s_ExternalRefs, -1);
    Functions::ZEntityManager_NewEntity->Call(Globals::EntityManager, s_Key, "", s_KeyRes, s_Scene.m_entityRef, s_ExternalRefs, -1);

    if (!s_Spawner || !s_Key) {
        Toast("Spawn failed");
        return;
    }

    const SItem& s_Item = m_Items[m_CategoryItems[m_ItemIndex]];

    SMatrix s_Where;

    if (!GetSpawnTransform(s_Where, 1.5f))
        return;

    s_Where.Trans.z += 1.0f; // drop it from about waist height

    auto* s_ItemSpawner = s_Spawner.QueryInterface<ZItemSpawner>();
    s_ItemSpawner->m_ePhysicsMode = ZItemSpawner::EPhysicsMode::EPM_DYNAMIC;
    s_ItemSpawner->m_rMainItemKey.m_entityRef = s_Key;
    s_ItemSpawner->m_rMainItemKey.m_pInterfaceRef = s_Key.QueryInterface<ZItemRepositoryKeyEntity>();
    s_ItemSpawner->m_rMainItemKey.m_pInterfaceRef->m_RepositoryId = s_Item.Id;
    s_ItemSpawner->m_bUsePlacementAttach = false;
    s_ItemSpawner->SetObjectToWorldMatrixFromEditor(s_Where);

    Functions::ZItemSpawner_RequestContentLoad->Call(s_ItemSpawner);

    Toast("Spawned " + s_Item.Name);
}

// ---------------------------------------------------------------------------
// Forge mode (aim and hold LT to pick up and move things, like BO2 forge menus)
// ---------------------------------------------------------------------------

namespace {
    // Visit an entity and everything its template spawned under it (meshes, collision, ...).
    // Stops after p_Max entities so grabbing never walks a whole level section.
    int ForEachInTree(const ZEntityRef& p_Root, const std::function<void(ZEntityRef)>& p_Callback, int p_Max = 256) {
        int s_Count = 0;
        p_Callback(p_Root);
        ++s_Count;

        std::queue<std::pair<ZEntityBlueprintFactoryBase*, ZEntityRef>> s_Queue;

        if (auto* s_RootFactory = p_Root.GetBlueprintFactory())
            s_Queue.emplace(s_RootFactory, p_Root);

        while (!s_Queue.empty() && s_Count < p_Max) {
            const auto [s_Factory, s_Root] = s_Queue.front();
            s_Queue.pop();

            for (int64_t i = 0; i < s_Factory->GetSubEntitiesCount() && s_Count < p_Max; ++i) {
                const ZEntityRef s_Sub = s_Factory->GetSubEntity(s_Root.m_pObj, static_cast<int>(i));

                if (!s_Sub.m_pObj)
                    continue;

                const auto s_Type = reinterpret_cast<uintptr_t>(*s_Sub.m_pObj);

                if (s_Type < 0x10000 || s_Type > 0x7FFFFFFFFFFF)
                    continue;

                p_Callback(s_Sub);
                ++s_Count;

                if (auto* s_SubFactory = s_Factory->GetSubEntityBlueprint(static_cast<int>(i));
                    s_SubFactory && s_SubFactory != s_Factory)
                    s_Queue.emplace(s_SubFactory, s_Sub);
            }
        }

        return s_Count;
    }

    // Collision and navmesh blockers don't follow a moved entity by themselves (that's why only
    // the model moved before), so push the new position into them too. Same as the SDK editor.
    void RefreshPhysics(const ZEntityRef& p_Root, bool p_Force) {
        ForEachInTree(p_Root, [&](ZEntityRef p_Entity) {
            auto* s_Spatial = p_Entity.QueryInterface<ZSpatialEntity>();

            if (auto* s_Static = p_Entity.QueryInterface<ZStaticPhysicsAspect>();
                s_Static && s_Static->m_pPhysicsObject && s_Spatial)
                s_Static->m_pPhysicsObject->SetTransform(s_Spatial->GetObjectToWorldMatrix());

            if (auto* s_Dynamic = p_Entity.QueryInterface<ZDynamicPhysicsAspect>();
                s_Dynamic && s_Dynamic->m_pPhysicsObject && s_Spatial)
                s_Dynamic->m_pPhysicsObject->SetTransform(s_Spatial->GetObjectToWorldMatrix());

            if (auto* s_Obstacle = p_Entity.QueryInterface<ZPFObstacleEntity>())
                Hooks::ZPFObstacleEntity_UpdateObstacle->Call(
                    s_Obstacle, s_Obstacle->m_nObstacleBlockageFlags, s_Obstacle->m_bEnabled, p_Force
                );
        });
    }
}

namespace {
    struct SBox {
        float4 Min { 1e9f, 1e9f, 1e9f, 0.f };
        float4 Max { -1e9f, -1e9f, -1e9f, 0.f };
        bool Valid = false;

        void Add(const float4& p) {
            Min = float4(std::min(Min.x, p.x), std::min(Min.y, p.y), std::min(Min.z, p.z), 0.f);
            Max = float4(std::max(Max.x, p.x), std::max(Max.y, p.y), std::max(Max.z, p.z), 0.f);
            Valid = true;
        }

        bool Contains(const float4& p, float p_Pad) const {
            return Valid && p.x >= Min.x - p_Pad && p.x <= Max.x + p_Pad && p.y >= Min.y - p_Pad &&
                p.y <= Max.y + p_Pad && p.z >= Min.z - p_Pad && p.z <= Max.z + p_Pad;
        }
    };

    // World-space box around every model in the object.
    SBox ObjectBounds(const ZEntityRef& p_Root) {
        SBox s_Box;

        ForEachInTree(p_Root, [&](ZEntityRef p_Entity) {
            auto* s_Geom = p_Entity.QueryInterface<ZGeomEntity>();

            if (!s_Geom)
                return;

            const auto* s_Bounded = static_cast<ZBoundedEntity*>(s_Geom);
            const SMatrix m = s_Bounded->GetObjectToWorldMatrix();
            const SVector3& c = s_Bounded->m_vCenter;
            const SVector3& h = s_Bounded->m_vHalfSize;

            if (h.x > 40.f || h.y > 40.f || h.z > 40.f)
                return; // something huge (terrain etc.) isn't "the object"

            for (int i = 0; i < 8; ++i) {
                const float x = c.x + ((i & 1) ? h.x : -h.x);
                const float y = c.y + ((i & 2) ? h.y : -h.y);
                const float z = c.z + ((i & 4) ? h.z : -h.z);
                s_Box.Add(m.Trans + m.XAxis * x + m.YAxis * y + m.ZAxis * z);
            }
        });

        return s_Box;
    }
}

bool DeckMenu::ForgeGrab() {
    const auto s_Camera = Functions::GetCurrentCamera->Call();

    if (!s_Camera || !Globals::CollisionManager || !*Globals::CollisionManager) {
        Toast("Forge: no camera / collision system");
        return false;
    }

    const SMatrix s_Cam = s_Camera->GetObjectToWorldMatrix();
    const float4 s_Dir = s_Cam.ZAxis * -1.f;
    auto s_Hitman = SDK()->GetLocalPlayer();

    // Start the ray just past 47, so the third-person camera doesn't hit him first.
    float s_StartT = 0.f;

    if (auto* s_HitmanSpatial = PlayerSpatial(s_Hitman)) {
        const float4 s_ToMe = s_HitmanSpatial->GetObjectToWorldMatrix().Trans - s_Cam.Trans;
        const float s_T = s_ToMe.x * s_Dir.x + s_ToMe.y * s_Dir.y + s_ToMe.z * s_Dir.z;

        if (s_T > 0.f && s_T < 6.f)
            s_StartT = s_T + 0.7f;
    }

    const float4 s_From = s_Cam.Trans + s_Dir * s_StartT;
    ZRayQueryInput s_In { .m_vFrom = s_From, .m_vTo = s_From + s_Dir * 80.f };
    ZRayQueryOutput s_Out {};

    if (!(*Globals::CollisionManager)->RayCastClosestHit(s_In, &s_Out)) {
        Toast("Forge: aim at something (nothing in range)");
        return false;
    }

    if (!s_Out.m_pBlockingSpatialEntity.m_pInterfaceRef) {
        Toast("Forge: hit something that can't be moved");
        return false;
    }

    // Move the whole thing: an NPC, an item, or else the prop that was hit.
    ZEntityRef s_Target = s_Out.m_pBlockingSpatialEntity.m_entityRef;
    const char* s_Kind = "object";
    int s_Depth = 0;

    for (ZEntityRef s_Walk = s_Out.m_pBlockingSpatialEntity.m_entityRef; s_Walk && s_Depth < 12;
         s_Walk = s_Walk.GetLogicalParent(), ++s_Depth) {
        if (s_Hitman && s_Walk == s_Hitman.m_entityRef) {
            Toast("Forge: that's 47 - aim past him");
            return false;
        }

        if (s_Walk.QueryInterface<ZActor>()) {
            s_Target = s_Walk;
            s_Kind = "NPC";
            break;
        }

        if (auto* s_Item = s_Walk.QueryInterface<ZHM5Item>()) {
            if (s_Item->m_rGeomentity)
                s_Target = s_Item->m_rGeomentity.m_entityRef;

            s_Kind = "item";
            break;
        }
    }

    // For scenery, move the prop's whole template (model + collision together) as long as it's
    // a small, self-contained object - not a big chunk of the level.
    if (std::string_view(s_Kind) == "object") {
        const ZEntityRef s_Root = s_Target.GetClosestParentWithBlueprintFactory();

        if (s_Root && s_Root.QueryInterface<ZSpatialEntity>() && (!s_Hitman || !s_Root.IsAnyParent(s_Hitman.m_entityRef))) {
            const int s_Size = ForEachInTree(s_Root, [](ZEntityRef) {}, 65);

            if (s_Size <= 64)
                s_Target = s_Root;
        }
    }

    auto* s_Spatial = s_Target.QueryInterface<ZSpatialEntity>();

    if (!s_Spatial) {
        Toast("Forge: hit something that can't be moved");
        return false;
    }

    const SMatrix s_Obj = s_Spatial->GetObjectToWorldMatrix();
    const float4 s_Off = s_Obj.Trans - s_Cam.Trans;

    m_ForgeTarget = s_Target;
    m_ForgeDistance = std::clamp(std::sqrt(s_Off.x * s_Off.x + s_Off.y * s_Off.y + s_Off.z * s_Off.z), 1.5f, 25.f);
    m_ForgeStartRot = s_Obj;
    m_ForgeYaw = 0.f;
    m_ForgeCamYawAtGrab = std::atan2(s_Dir.y, s_Dir.x);
    m_ForgeHolding = true;
    g_MaskDpad = true;

    // Look for collision pieces that aren't part of the object's own template but sit inside it
    // (level designers often add separate blockers for desks, vaults, counters...).
    m_ForgeCompanions.clear();

    if (std::string_view(s_Kind) == "object") {
        const SBox s_Box = ObjectBounds(s_Target);

        if (s_Box.Valid) {
            std::unordered_set<void*> s_Own;
            ForEachInTree(s_Target, [&](ZEntityRef e) { s_Own.insert(e.m_pObj); });

            // Search the surrounding part of the level (a few template levels up).
            ZEntityRef s_Scope = s_Target;

            for (int i = 0; i < 3; ++i) {
                const ZEntityRef s_Up = s_Scope.GetClosestParentWithBlueprintFactory();

                if (!s_Up)
                    break;

                s_Scope = s_Up;
            }

            ForEachInTree(s_Scope, [&](ZEntityRef p_Entity) {
                if (s_Own.contains(p_Entity.m_pObj) || m_ForgeCompanions.size() >= 24)
                    return;

                if (!p_Entity.QueryInterface<ZStaticPhysicsAspect>() && !p_Entity.QueryInterface<ZPFObstacleEntity>())
                    return;

                auto* s_Spatial = p_Entity.QueryInterface<ZSpatialEntity>();

                if (!s_Spatial)
                    return;

                const SMatrix s_M = s_Spatial->GetObjectToWorldMatrix();

                if (s_Box.Contains(s_M.Trans, 0.25f))
                    m_ForgeCompanions.push_back({ p_Entity, s_M });
            }, 6000);
        }
    }

    Toast(std::string("Forge: grabbed ") + s_Kind +
        (m_ForgeCompanions.empty() ? std::string() : " (+" + std::to_string(m_ForgeCompanions.size()) + " collision)"));
    return true;
}

void DeckMenu::ForgeRelease() {
    if (m_ForgeHolding && m_ForgeTarget) {
        RefreshPhysics(m_ForgeTarget, true); // settle collision + navmesh where it was dropped

        for (const auto& s_Comp : m_ForgeCompanions)
            RefreshPhysics(s_Comp.Entity, true);
    }

    m_ForgeCompanions.clear();
    m_ForgeHolding = false;
    m_ForgeTarget = {};
    g_MaskDpad = false;
}

void DeckMenu::UpdateForge(const SPad& p_Pad, uint16_t p_Pressed, float p_RealDelta, bool p_InFreeCam) {
    if (!m_Forge) {
        if (m_ForgeHolding)
            ForgeRelease();

        return;
    }

    // Grab / drop: hold LT normally, or press Y to toggle while in the free camera (LT flies down there).
    bool s_WantHold = m_ForgeHolding;

    if (p_InFreeCam) {
        if (p_Pressed & c_Y)
            s_WantHold = !m_ForgeHolding;
    }
    else {
        s_WantHold = p_Pad.LTValue > 0.5f;
    }

    if (s_WantHold && !m_ForgeHolding) {
        // Only try once per press (each failure explains itself in a message).
        if (p_InFreeCam || !m_ForgePrevLT)
            ForgeGrab();
    }
    else if (!s_WantHold && m_ForgeHolding) {
        ForgeRelease();
    }

    m_ForgePrevLT = p_Pad.LTValue > 0.5f;

    if (!m_ForgeHolding)
        return;

    auto* s_Spatial = m_ForgeTarget.QueryInterface<ZSpatialEntity>();
    const auto s_Camera = Functions::GetCurrentCamera->Call();

    if (!s_Spatial || !s_Camera) {
        ForgeRelease();
        return;
    }

    // D-pad: up/down pushes away / pulls closer, left/right spins (hold to keep going).
    const float s_Step = p_RealDelta;

    if (p_Pad.Buttons & c_DpadUp) m_ForgeDistance += 4.f * s_Step;
    if (p_Pad.Buttons & c_DpadDown) m_ForgeDistance -= 4.f * s_Step;
    if (p_Pad.Buttons & c_DpadLeft) m_ForgeYaw += 2.5f * s_Step;
    if (p_Pad.Buttons & c_DpadRight) m_ForgeYaw -= 2.5f * s_Step;
    m_ForgeDistance = std::clamp(m_ForgeDistance, 1.f, 40.f);

    const SMatrix s_Cam = s_Camera->GetObjectToWorldMatrix();
    const float4 s_Dir = s_Cam.ZAxis * -1.f;

    // Keep the object facing the same way relative to the camera, plus the D-pad spin.
    const float s_Turn = (std::atan2(s_Dir.y, s_Dir.x) - m_ForgeCamYawAtGrab) + m_ForgeYaw;
    const float c = std::cos(s_Turn), sn = std::sin(s_Turn);

    auto RotZ = [&](const float4& v) { return float4(v.x * c - v.y * sn, v.x * sn + v.y * c, v.z, v.w); };

    SMatrix s_New = m_ForgeStartRot;
    s_New.XAxis = RotZ(m_ForgeStartRot.XAxis);
    s_New.YAxis = RotZ(m_ForgeStartRot.YAxis);
    s_New.ZAxis = RotZ(m_ForgeStartRot.ZAxis);
    const float4 s_Pos = s_Cam.Trans + s_Dir * m_ForgeDistance;
    s_New.Trans = float4(s_Pos.x, s_Pos.y, s_Pos.z, 1.f);

    s_Spatial->SetObjectToWorldMatrixFromEditor(s_New);
    RefreshPhysics(m_ForgeTarget, false);

    // Carry the extra collision pieces with the same move and spin.
    for (const auto& s_Comp : m_ForgeCompanions) {
        auto* s_CompSpatial = s_Comp.Entity.QueryInterface<ZSpatialEntity>();

        if (!s_CompSpatial)
            continue;

        SMatrix s_C = s_Comp.Start;
        s_C.XAxis = RotZ(s_Comp.Start.XAxis);
        s_C.YAxis = RotZ(s_Comp.Start.YAxis);
        s_C.ZAxis = RotZ(s_Comp.Start.ZAxis);
        const float4 s_Rel = RotZ(s_Comp.Start.Trans - m_ForgeStartRot.Trans);
        s_C.Trans = float4(s_New.Trans.x + s_Rel.x, s_New.Trans.y + s_Rel.y, s_New.Trans.z + s_Rel.z, 1.f);

        s_CompSpatial->SetObjectToWorldMatrixFromEditor(s_C);
        RefreshPhysics(s_Comp.Entity, false);
    }
}

// ---------------------------------------------------------------------------
// Revive everyone, quick save / load, wall-piercing bullets
// ---------------------------------------------------------------------------

void DeckMenu::ReviveEveryone() {
    if (!Globals::ActorManager)
        return;

    int s_Revived = 0;

    for (int i = 0; i < c_MaxActors; ++i) {
        ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

        if (!IsPresent(s_Actor) || (!s_Actor->IsDead() && !s_Actor->IsPacified()))
            continue;

        Functions::ZActor_ReviveActor->Call(s_Actor);
        ++s_Revived;
    }

    Toast(s_Revived == 0 ? std::string("Nobody to revive") : "Revived " + std::to_string(s_Revived) + " NPCs");
}

ZEntityRef DeckMenu::GetLevelControl() {
    // The game's own level-control entity has "SaveQuick" / "LoadQuick" inputs (same as the SDK's
    // QuickSave mod uses). Make one in the current level the first time it's needed.
    if (m_LevelControl)
        return m_LevelControl;

    if (!Globals::Hitman5Module || !Globals::Hitman5Module->m_pEntitySceneContext ||
        !Globals::Hitman5Module->m_pEntitySceneContext->m_pScene)
        return {};

    TResourcePtr<ZTemplateEntityFactory> s_Resource;
    Globals::ResourceManager->GetResourcePtr(s_Resource, ResId<"[modules:/zlevelcontrolentity.class].pc_entitytype">, 0);

    if (!s_Resource)
        return {};

    SExternalReferences s_ExternalRefs;
    Functions::ZEntityManager_NewEntity->Call(
        Globals::EntityManager, m_LevelControl, "", s_Resource,
        Globals::Hitman5Module->m_pEntitySceneContext->m_pScene.m_entityRef, s_ExternalRefs, -1
    );

    return m_LevelControl;
}

void DeckMenu::DoQuickSave(bool p_Load) {
    if (!SDK()->GetLocalPlayer()) {
        Toast("Load into a level first");
        return;
    }

    const ZEntityRef s_Control = GetLevelControl();

    if (!s_Control) {
        Toast(p_Load ? "Can't quick load here" : "Can't quick save here");
        return;
    }

    s_Control.SignalInputPin(p_Load ? "LoadQuick" : "SaveQuick");
    Toast(p_Load ? "Quick loading..." : "Quick saved");
}

DEFINE_PLUGIN_DETOUR(DeckMenu, bool, OnQuickSave, ZSaveSlotManager* th, SSaveGameMetaData& p_MetaData,
    TFnSaveStatusCallback* p_Callback, TArrayRef<uint32_t> p_ResourceIndices) {
    // Saves made this way aren't marked online by the game, which would make them offline-only saves.
    if (Globals::OnlineManager)
        p_MetaData.m_bIsOnline = Globals::OnlineManager->IsConnected();

    return { HookAction::Continue() };
}

namespace {
    // Same data change as the mod SDK's TitaniumBullets mod: point these ammo types at the game's
    // own "penetrating" ammo config.
    constexpr const char c_PierceAmmoConfig[] = "87ae0524-2f22-4fe0-82e1-84a050b43cf0";

    const char* c_PierceTargets[] = {
        "06f7302c-60f5-41d6-9c5f-6f0659efeea4", "1064bfbe-61d0-40e6-ac05-4a2c210a6e13",
        "1d43a4aa-1bdb-4318-b97f-ebb2427d63cf", "270de950-858a-46cb-9c84-4007a5f914fc",
        "298cc6ab-41fc-475c-a9a7-afdb79d69017", "2d9d14aa-ca9d-4393-a793-8b0412eb0176",
        "357e6077-6ed0-4f5a-955a-bdf1331c3ecf", "38b41bbb-2bb3-4e83-9ccd-86a806f8cc4c",
        "57564829-af0a-4369-af40-f5943d3c1b6a", "a25320e6-fd52-4c74-92f6-61f9fc157fc9",
        "a29c35c2-526f-447e-b6ae-b15ad64bba67", "c86f2315-ac67-4df1-bdc2-d18e45e0506e",
        "d6ad5fd8-e673-4852-8062-3d790fb2b1d8", "de4a2ec0-8fdf-488e-a564-2610383cf2c3",
        "e1f41c79-bbd6-4fd1-b2df-30628d39c767", "e5e70578-d49b-446c-900b-5ccbf3c1985f",
        "e6dfcbaa-10bc-454f-a793-4a72e7db4241", "eb374e6a-5ebc-4452-8b07-65516139f3e8",
        "f9886fb6-8b04-4e23-b7e9-0eb16aa34057", "fb1ed921-817d-4ced-9e0d-85743fb23aaa",
    };
}

void DeckMenu::SetWallPierce(bool p_Enabled, bool p_Quiet) {
    TResourcePtr<ZTemplateEntityFactory> s_Repo;
    Globals::ResourceManager->GetResourcePtr(s_Repo, ResId<"[assembly:/repository/pro.repo].pc_repo">, 0);

    if (!s_Repo || s_Repo.GetResourceInfo().status != RESOURCE_STATUS_VALID) {
        if (!p_Quiet)
            Toast("Load into a level first");

        return;
    }

    auto* s_Data = static_cast<THashMap<ZRepositoryID, ZDynamicObject, TDefaultHashMapPolicy<ZRepositoryID>>*>(
        s_Repo.GetResourceData()
    );

    auto FindAmmoConfig = [&](const ZRepositoryID& p_Id) -> SDynamicObjectKeyValuePair* {
        auto it = s_Data->find(p_Id);

        if (it == s_Data->end())
            return nullptr;

        auto* s_Entries = it->second.As<TArray<SDynamicObjectKeyValuePair>>();

        if (!s_Entries)
            return nullptr;

        for (auto& s_Entry : *s_Entries)
            if (s_Entry.sKey == "AmmoConfig")
                return &s_Entry;

        return nullptr;
    };

    if (p_Enabled && !m_WallPierce) {
        m_OriginalAmmoConfigs.clear();

        for (const char* s_Target : c_PierceTargets) {
            const ZRepositoryID s_Id { ZString(std::string_view(s_Target)) };
            auto* s_Pair = FindAmmoConfig(s_Id);

            if (!s_Pair)
                continue;

            m_OriginalAmmoConfigs.emplace_back(s_Id, s_Pair->value);

            if (s_Pair->value.As<ZRepositoryID>())
                s_Pair->value = ZRepositoryID(ZString(std::string_view(c_PierceAmmoConfig)));
            else
                s_Pair->value = ZString(std::string_view(c_PierceAmmoConfig));
        }

        if (m_OriginalAmmoConfigs.empty()) {
            m_WantWallPierce = false;

            if (!p_Quiet)
                Toast("Couldn't find the ammo data (game update?)");

            return;
        }

        m_WallPierce = true;
        m_WantWallPierce = false;

        if (!p_Quiet)
            Toast("Wall-piercing on - applies to guns you pick up or reload into from now");
    }
    else if (!p_Enabled && m_WallPierce) {
        for (const auto& [s_Id, s_Original] : m_OriginalAmmoConfigs)
            if (auto* s_Pair = FindAmmoConfig(s_Id))
                s_Pair->value = s_Original;

        m_OriginalAmmoConfigs.clear();
        m_WallPierce = false;
        m_WantWallPierce = false;
        Toast("Wall-piercing off");
    }
}

// ---------------------------------------------------------------------------
// 47's speed: add extra movement in the direction he's already moving
// ---------------------------------------------------------------------------

void DeckMenu::UpdateMoveSpeed() {
    auto* s_Spatial = PlayerSpatial(SDK()->GetLocalPlayer());

    if (!s_Spatial || m_MoveSpeedIndex == 0 || m_Noclip || m_FreeCam || m_MenuOpen) {
        m_HaveLastPos = false;
        return;
    }

    SMatrix s_Me = s_Spatial->GetObjectToWorldMatrix();
    const float4 s_Pos = s_Me.Trans;

    if (!m_HaveLastPos) {
        m_LastPos = s_Pos;
        m_HaveLastPos = true;
        return;
    }

    // How far the game moved him this frame (flat only, so jumps/falls/stairs stay normal).
    float4 s_Step = s_Pos - m_LastPos;
    s_Step.z = 0.f;
    s_Step.w = 0.f;
    const float s_Len = std::sqrt(s_Step.x * s_Step.x + s_Step.y * s_Step.y);

    // Ignore standing still and teleports (loading, cutscenes, the menu's own teleports).
    if (s_Len < 0.0005f || s_Len > 1.0f) {
        m_LastPos = s_Pos;
        return;
    }

    const float4 s_Extra = s_Step * (c_MoveSpeeds[m_MoveSpeedIndex] - 1.f);

    // Don't push him through walls: check the path at chest height first.
    if (Globals::CollisionManager && *Globals::CollisionManager) {
        // Start just outside 47's own body so the ray doesn't hit him.
        const float4 s_Dir = s_Step * (1.f / s_Len);
        const float4 s_From = float4(s_Pos.x, s_Pos.y, s_Pos.z + 1.0f, 1.f) + s_Dir * 0.35f;
        const float s_ExtraLen = s_Len * (c_MoveSpeeds[m_MoveSpeedIndex] - 1.f);
        const float4 s_To = s_From + s_Dir * (s_ExtraLen + 0.3f);
        ZRayQueryInput s_In { .m_vFrom = s_From, .m_vTo = s_To };
        ZRayQueryOutput s_Out {};

        if ((*Globals::CollisionManager)->RayCastClosestHit(s_In, &s_Out) && s_Out.m_pBlockingSpatialEntity.m_pInterfaceRef) {
            auto s_Hitman = SDK()->GetLocalPlayer();
            const ZEntityRef& s_Hit = s_Out.m_pBlockingSpatialEntity.m_entityRef;

            // Something other than 47 himself is in the way: no boost this frame.
            if (!s_Hitman || !(s_Hit == s_Hitman.m_entityRef || s_Hit.IsAnyParent(s_Hitman.m_entityRef))) {
                m_LastPos = s_Pos;
                return;
            }
        }
    }

    s_Me.Trans = s_Pos + s_Extra;
    s_Spatial->SetObjectToWorldMatrixFromEditor(s_Me);
    m_LastPos = s_Me.Trans;
}

void DeckMenu::RevealLeader() {
    // In a showdown the leader is one of the suspects. The game keeps them as a hidden contract
    // target, so look for that and point them out.
    if (!Globals::ActorManager)
        return;

    std::vector<std::string> s_Found;

    for (int i = 0; i < c_MaxActors; ++i) {
        ZActor* s_Actor = Globals::ActorManager->m_aActors[i].m_pInterfaceRef;

        if (!s_Actor || !s_Actor->IsAlive() || !s_Actor->m_bContractTargetHidden)
            continue;

        s_Found.emplace_back(s_Actor->m_sActorName.c_str(), s_Actor->m_sActorName.size());
    }

    if (s_Found.empty()) {
        Toast("No hidden leader here (works in Freelancer showdowns)");
        return;
    }

    if (s_Found.size() > 1) {
        Toast("Couldn't single out the leader (" + std::to_string(s_Found.size()) + " hidden targets)");
        return;
    }

    // Pre-select them in the NPC picker so Go to / Bring / Kill work straight away.
    {
        std::scoped_lock s_Lock(m_ToastMutex);
        m_NpcPickName = s_Found[0];
    }

    Toast("The leader is " + s_Found[0] + " (selected in the NPCs menu)");
}

DEFINE_PLUGIN_DETOUR(DeckMenu, ZEvergreenCampaignManager*, ZEvergreenCampaignManager_OnGenerate,
    ZEvergreenCampaignManager* th) {
    if (!th || !th->m_rSeed.m_entityRef)
        return { HookAction::Continue() };

    if (m_SeedMode == 1) {
        static std::mt19937 s_Rng(std::random_device {}());
        const int s_Seed = static_cast<int>(s_Rng());
        th->m_rSeed.m_entityRef.SignalInputPin("SetValue", ZObjectRef::From(s_Seed));
    }
    else if (m_SeedMode == 2 && m_HaveLastSeed) {
        th->m_rSeed.m_entityRef.SignalInputPin("SetValue", ZObjectRef::From(m_LastSeed));
    }

    // Remember whatever this campaign ends up using, for "Repeat last".
    m_LastSeed = th->m_rSeed.m_entityRef.GetProperty<int>("m_nValue").Get();
    m_HaveLastSeed = true;

    return { HookAction::Continue() };
}

// ---------------------------------------------------------------------------
// Drawing (sized for the Deck's 1280x800 screen)
// ---------------------------------------------------------------------------

namespace {
    float EaseOutCubic(float t) { t = std::clamp(t, 0.f, 1.f); return 1.f - (1.f - t) * (1.f - t) * (1.f - t); }
    float EaseOutBack(float t) {
        t = std::clamp(t, 0.f, 1.f);
        constexpr float c1 = 1.70158f, c3 = c1 + 1.f;
        return 1.f + c3 * std::pow(t - 1.f, 3.f) + c1 * std::pow(t - 1.f, 2.f);
    }
    ImU32 Rgba(int r, int g, int b, float a) {
        return IM_COL32(r, g, b, static_cast<int>(std::clamp(a, 0.f, 1.f) * 255.f));
    }
}

void DeckMenu::OnDrawUI(bool p_HasFocus) {
    // Black and red, sharp corners, BO2-style layout on the right side of the screen.
    const float dt = std::min(ImGui::GetIO().DeltaTime, 0.05f);
    m_Pulse += dt;

    const ImGuiViewport* s_Viewport = ImGui::GetMainViewport();
    const float s = std::max(1.0f, s_Viewport->Size.y / 800.f);
    ImDrawList* s_Fg = ImGui::GetForegroundDrawList();

    ImFont* s_Bold = SDK()->GetImGuiBoldFont();
    ImFont* s_Black = SDK()->GetImGuiBlackFont();
    ImFont* s_Medium = SDK()->GetImGuiMediumFont();

    auto Text = [&](ImFont* p_Font, float p_Size, ImVec2 p_Pos, ImU32 p_Col, const char* p_Str) {
        s_Fg->AddText(p_Font, p_Size, p_Pos, p_Col, p_Str);
    };
    auto TextWidth = [&](ImFont* p_Font, float p_Size, const char* p_Str) {
        return p_Font->CalcTextSizeA(p_Size, FLT_MAX, 0.f, p_Str).x;
    };

    // ---- Toast: slides down from the top and fades out.
    std::string s_ToastText;
    float s_ToastLeft = 0.f;

    {
        // Counted down here (render thread) so messages also expire while the game is paused.
        std::scoped_lock s_Lock(m_ToastMutex);

        if (m_ToastTimeLeft > 0.f)
            m_ToastTimeLeft -= dt;

        s_ToastText = m_ToastText;
        s_ToastLeft = m_ToastTimeLeft;
    }

    m_ToastAnim += (s_ToastLeft > 0.f ? 1.f : -1.f) * dt / 0.22f;
    m_ToastAnim = std::clamp(m_ToastAnim, 0.f, 1.f);

    if (m_ToastAnim > 0.f && !s_ToastText.empty()) {
        const float k = EaseOutCubic(m_ToastAnim);
        const float s_Size = 17.f * s;
        const float s_W = TextWidth(s_Bold, s_Size, s_ToastText.c_str()) + 24.f * s;
        const ImVec2 s_Min(
            s_Viewport->Pos.x + (s_Viewport->Size.x - s_W) * 0.5f,
            s_Viewport->Pos.y + (24.f - 30.f * (1.f - k)) * s
        );
        const ImVec2 s_Max(s_Min.x + s_W, s_Min.y + 30.f * s);
        const float s_Glow = 0.65f + 0.35f * std::sin(m_Pulse * 5.f);

        s_Fg->AddRectFilled(s_Min, s_Max, Rgba(0, 0, 0, 0.93f * k));
        s_Fg->AddRect(s_Min, s_Max, Rgba(200, 16, 46, k * s_Glow), 0.f, 0, 1.5f * s);
        Text(s_Bold, s_Size, ImVec2(s_Min.x + 12.f * s, s_Min.y + 6.f * s), Rgba(255, 255, 255, k), s_ToastText.c_str());
    }

    // ---- Forge crosshair: a small square in the middle of the screen (filled while holding).
    if (m_Forge && !m_MenuOpen) {
        const ImVec2 c(s_Viewport->Pos.x + s_Viewport->Size.x * 0.5f, s_Viewport->Pos.y + s_Viewport->Size.y * 0.5f);
        const float r = (m_ForgeHolding ? 7.f : 5.f) * s;

        if (m_ForgeHolding)
            s_Fg->AddRectFilled(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), Rgba(200, 16, 46, 0.85f));

        s_Fg->AddRect(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), Rgba(255, 255, 255, 0.9f), 0.f, 0, 1.5f * s);
    }

    // ---- Open / close: slide in from the right with a fade.
    const bool s_Open = m_MenuOpen;
    m_OpenAnim += (s_Open ? dt / 0.20f : -dt / 0.15f);
    m_OpenAnim = std::clamp(m_OpenAnim, 0.f, 1.f);

    if (m_OpenAnim <= 0.f) {
        m_HighlightY = -1.f;
        m_WasOpen = false;
        return;
    }

    const float A = s_Open ? EaseOutCubic(m_OpenAnim) : m_OpenAnim * m_OpenAnim; // alpha
    const float s_Slide = s_Open ? EaseOutBack(m_OpenAnim) : m_OpenAnim;

    const EMenu s_Menu = m_Menu;
    const auto& s_Items = MenuItems(s_Menu);
    const int s_ItemCount = static_cast<int>(s_Items.size());
    const int s_Selected = std::min(m_Selected.load(), s_ItemCount - 1);

    // Submenu changed: restart the row slide-in and snap the highlight.
    if (s_Menu != m_DrawnMenu || (s_Open && !m_WasOpen)) {
        m_DrawnMenu = s_Menu;
        m_SubTime = 0.f;
        m_HighlightY = static_cast<float>(s_Selected);
    }

    m_WasOpen = s_Open;
    m_SubTime = std::min(10.f, m_SubTime + dt);

    if (m_HighlightY < 0.f)
        m_HighlightY = static_cast<float>(s_Selected);

    // Smoothly glide the selection bar (frame-rate independent).
    m_HighlightY += (s_Selected - m_HighlightY) * (1.f - std::exp(-dt * 22.f));

    // Toggle "pop".
    if (m_PopCounter != m_SeenPopCounter) {
        m_SeenPopCounter = m_PopCounter;
        m_PopTime = 0.f;
    }

    m_PopTime = std::min(1.f, m_PopTime + dt / 0.28f);

    const float s_Width = 370.f * s;
    const float s_HeaderH = 58.f * s;
    const float s_SubH = 28.f * s;
    const float s_RowH = 32.f * s;
    const float s_FootH = 26.f * s;
    // A selected picker (NPC / category / item / outfit) gets a second line showing its full name.
    const bool s_SelIsPicker = ItemValue(s_Items[s_Selected]).starts_with("\x01");
    const float s_DetailH = s_SelIsPicker ? s_RowH : 0.f;
    m_HighlightH += ((s_SelIsPicker ? 2.f : 1.f) - m_HighlightH) * (1.f - std::exp(-dt * 22.f));

    const float s_Height = s_HeaderH + s_SubH + s_RowH * s_ItemCount + s_DetailH + 8.f * s + s_FootH;

    const float s_OffX = (1.f - s_Slide) * (s_Width + 60.f * s);
    const ImVec2 p0(s_Viewport->Pos.x + s_Viewport->Size.x - s_Width - 40.f * s + s_OffX, s_Viewport->Pos.y + 90.f * s);
    const ImVec2 p1(p0.x + s_Width, p0.y + s_Height);

    const float s_Pulse = 0.5f + 0.5f * std::sin(m_Pulse * 4.f); // 0..1, ~0.64 Hz

    // Panel.
    s_Fg->AddRectFilled(p0, p1, Rgba(0, 0, 0, 0.93f * A));

    // Header, with a light sweep that runs across it every few seconds.
    s_Fg->AddRectFilled(p0, ImVec2(p1.x, p0.y + s_HeaderH), Rgba(200, 16, 46, A));
    {
        const float s_Period = 3.5f;
        const float t = std::fmod(m_Pulse, s_Period) / 0.6f; // sweep lasts 0.6 s

        if (t < 1.f) {
            const float x = p0.x - 60.f * s + t * (s_Width + 120.f * s);
            const float x0 = std::max(p0.x, x - 30.f * s), x1 = std::min(p1.x, x + 30.f * s);

            if (x1 > x0)
                s_Fg->AddRectFilledMultiColor(
                    ImVec2(x0, p0.y), ImVec2(x1, p0.y + s_HeaderH),
                    Rgba(255, 255, 255, 0.f), Rgba(255, 255, 255, 0.22f * A),
                    Rgba(255, 255, 255, 0.22f * A), Rgba(255, 255, 255, 0.f)
                );
        }
    }

    Text(s_Black, 26.f * s, ImVec2(p0.x + 14.f * s, p0.y + 7.f * s), Rgba(255, 255, 255, A), "DECK MENU");

    // Author tag, sitting on the title's baseline.
    {
        const float s_TitleW = TextWidth(s_Black, 26.f * s, "DECK MENU");
        Text(s_Bold, 13.f * s, ImVec2(p0.x + 14.f * s + s_TitleW + 8.f * s, p0.y + 18.f * s),
            Rgba(255, 255, 255, A * 0.85f), "BY BLOCKS");
    }
    Text(s_Bold, 13.f * s, ImVec2(p0.x + 14.f * s, p0.y + 36.f * s), Rgba(0, 0, 0, A), "WORLD OF ASSASSINATION");

    // Barcode, Agent 47 style; bars draw in from the right when the menu opens.
    {
        static constexpr float c_Bars[] = { 2, 1, 1, 3, 2, 1, 3, 1, 1, 2, 2, 1, 3, 2, 1, 1, 2 };
        constexpr int c_N = static_cast<int>(std::size(c_Bars));
        float x = p1.x - 14.f * s;
        const float y0 = p0.y + 12.f * s, y1 = p0.y + 40.f * s;
        const int s_Shown = static_cast<int>(std::ceil(EaseOutCubic(m_OpenAnim) * c_N));

        for (int i = c_N - 1; i >= 0; --i) {
            const float w = c_Bars[i] * 1.6f * s;

            if (i % 2 == 0 && (c_N - i) <= s_Shown)
                s_Fg->AddRectFilled(ImVec2(x - w, y0), ImVec2(x, y1), Rgba(0, 0, 0, A));

            x -= w;
        }
    }

    // Submenu title (slides in with the rows).
    const float s_SubK = EaseOutCubic(m_SubTime / 0.25f);
    float y = p0.y + s_HeaderH;
    Text(s_Bold, 15.f * s, ImVec2(p0.x + (14.f + 20.f * (1.f - s_SubK)) * s, y + 6.f * s),
        Rgba(200, 16, 46, A * s_SubK), MenuTitle(s_Menu));
    s_Fg->AddLine(ImVec2(p0.x, y + s_SubH), ImVec2(p1.x, y + s_SubH), Rgba(200, 16, 46, A), 1.5f * s);
    y += s_SubH + 4.f * s;
    const float s_RowsTop = y;

    // Selection bar: glides between rows and pulses between two reds.
    {
        const float hy = s_RowsTop + m_HighlightY * s_RowH;
        const ImVec2 r0(p0.x + 1.f * s, hy), r1(p1.x - 1.f * s, hy + s_RowH * m_HighlightH);
        const int s_R = static_cast<int>(185 + 45 * s_Pulse);
        s_Fg->AddRectFilled(r0, r1, Rgba(s_R, 16, 46, A));
        s_Fg->AddRectFilled(r0, ImVec2(r0.x + (3.f + 2.f * s_Pulse) * s, r1.y), Rgba(255, 255, 255, A));
    }

    // Rows, staggered slide-in when a menu opens.
    for (int i = 0; i < s_ItemCount; ++i) {
        const EItem s_Item = s_Items[i];
        const bool s_IsSel = i == s_Selected;
        const float s_RowK = EaseOutCubic((m_SubTime - i * 0.035f) / 0.18f);
        const float s_RowA = A * s_RowK;
        const float s_Dx = (1.f - s_RowK) * 24.f * s;

        const float s_TextSize = 18.f * s;
        const float s_TextY = y + (s_RowH - s_TextSize) * 0.5f;
        const ImU32 s_TextCol = s_IsSel ? Rgba(255, 255, 255, s_RowA) : Rgba(221, 221, 221, s_RowA);

        Text(s_Medium, s_TextSize, ImVec2(p0.x + 16.f * s + s_Dx, s_TextY), s_TextCol, ItemLabel(s_Item).c_str());

        const std::string s_Value = ItemValue(s_Item);
        const float s_Right = p1.x - 14.f * s + s_Dx;
        const bool s_Popping = m_PopItem == static_cast<int>(s_Item) && m_PopTime < 1.f;
        const float s_Pop = s_Popping ? 1.f + 0.45f * std::sin(m_PopTime * 3.14159f) : 1.f;

        if (s_Value == "ON" || s_Value == "OFF") {
            // Square checkbox; it pops when toggled.
            const float b = 13.f * s * s_Pop;
            const float cx = s_Right - 6.5f * s, cy = y + s_RowH * 0.5f;
            const ImVec2 b0(cx - b * 0.5f, cy - b * 0.5f), b1(cx + b * 0.5f, cy + b * 0.5f);
            const ImU32 s_Edge = s_IsSel ? Rgba(255, 255, 255, s_RowA) : Rgba(200, 16, 46, s_RowA);

            s_Fg->AddRect(b0, b1, s_Edge, 0.f, 0, 1.5f * s);

            if (s_Value == "ON") {
                const float in = 3.f * s * s_Pop;
                s_Fg->AddRectFilled(ImVec2(b0.x + in, b0.y + in), ImVec2(b1.x - in, b1.y - in), s_Edge);
            }
        }
        else if (s_Value.starts_with("\x01")) {
            const std::string s_Name = s_Value.substr(1);
            const float s_Size = s_TextSize;
            const float s_LabelW = TextWidth(s_Medium, s_TextSize, ItemLabel(s_Item).c_str());

            // Shorten with ".." to fit the space given (only when the full name doesn't fit).
            auto Fit = [&](const std::string& p_Str, float p_MaxW) {
                if (TextWidth(s_Bold, s_Size, p_Str.c_str()) <= p_MaxW)
                    return p_Str;

                std::string s_Cut = p_Str;

                while (!s_Cut.empty() && TextWidth(s_Bold, s_Size, (s_Cut + "..").c_str()) > p_MaxW)
                    s_Cut.pop_back();

                return s_Cut + "..";
            };

            if (s_IsSel) {
                // Second line: full name between arrows, across the whole panel.
                const float s_LineY = y + s_RowH + (s_RowH - s_Size) * 0.5f;
                const float s_Left = p0.x + 16.f * s + s_Dx;
                const float s_ArrowW = TextWidth(s_Bold, s_Size, "<");
                const float s_Nudge = 3.f * s * s_Pulse;
                const std::string s_Shown = Fit(s_Name, (s_Right - s_Left) - 2.f * s_ArrowW - 20.f * s);
                const float s_W = TextWidth(s_Bold, s_Size * s_Pop, s_Shown.c_str());
                const float s_Mid = (s_Left + s_Right) * 0.5f;

                Text(s_Bold, s_Size, ImVec2(s_Left - s_Nudge, s_LineY), s_TextCol, "<");
                Text(s_Bold, s_Size, ImVec2(s_Right - s_ArrowW + s_Nudge, s_LineY), s_TextCol, ">");
                Text(s_Bold, s_Size * s_Pop, ImVec2(s_Mid - s_W * 0.5f, s_LineY - (s_Size * s_Pop - s_Size) * 0.5f),
                    s_TextCol, s_Shown.c_str());
            }
            else {
                const float s_MaxW = (s_Right - (p0.x + 16.f * s + s_Dx)) - s_LabelW - 16.f * s;
                const std::string s_Shown = Fit(s_Name, s_MaxW);
                const float w = TextWidth(s_Bold, s_Size, s_Shown.c_str());
                Text(s_Bold, s_Size, ImVec2(s_Right - w, s_TextY), Rgba(170, 170, 170, s_RowA), s_Shown.c_str());
            }
        }
        else if (!s_Value.empty()) {
            // Submenu arrow nudges right on the selected row; values pop when changed.
            const float s_Nudge = (s_IsSel && s_Value == ">") ? 3.f * s * s_Pulse : 0.f;
            const float s_Size = s_TextSize * s_Pop;
            const float w = TextWidth(s_Bold, s_Size, s_Value.c_str());
            Text(s_Bold, s_Size, ImVec2(s_Right - w + s_Nudge, s_TextY - (s_Size - s_TextSize) * 0.5f), s_TextCol,
                s_Value.c_str());
        }

        // Action rows flash white briefly when run.
        if (s_Popping && s_Value.empty()) {
            const float f = 1.f - m_PopTime;
            s_Fg->AddRectFilled(ImVec2(p0.x + 1.f * s, y), ImVec2(p1.x - 1.f * s, y + s_RowH), Rgba(255, 255, 255, 0.35f * f * A));
        }

        y += s_RowH;

        if (s_IsSel)
            y += s_DetailH;
    }

    // Footer.
    const float s_FootY = p1.y - s_FootH;
    s_Fg->AddLine(ImVec2(p0.x, s_FootY), ImVec2(p1.x, s_FootY), Rgba(200, 16, 46, A), 1.5f * s);
    Text(s_Medium, 14.f * s, ImVec2(p0.x + 14.f * s, s_FootY + 5.f * s), Rgba(136, 136, 136, A),
        s_Menu == EMenu::Main ? "A select  -  B close" : "A select  -  B back");

    char s_Count[16];
    snprintf(s_Count, sizeof(s_Count), "%d/%d", s_Selected + 1, s_ItemCount);
    Text(s_Medium, 14.f * s, ImVec2(p1.x - 14.f * s - TextWidth(s_Medium, 14.f * s, s_Count), s_FootY + 5.f * s),
        Rgba(136, 136, 136, A), s_Count);

    // Outer border pulses gently.
    s_Fg->AddRect(p0, p1, Rgba(200, 16, 46, A * (0.7f + 0.3f * s_Pulse)), 0.f, 0, 1.5f * s);

    if (!m_XInputGetState)
        Text(s_Bold, 15.f * s, ImVec2(p0.x, p1.y + 6.f * s), Rgba(200, 16, 46, A), "CONTROLLER NOT FOUND (XINPUT MISSING)");
}

// ---------------------------------------------------------------------------
// Scene / weapon hooks
// ---------------------------------------------------------------------------

DEFINE_PLUGIN_DETOUR(DeckMenu, void, OnClearScene, ZEntitySceneContext* th, bool p_FullyUnloadScene) {
    // The cripple box entities die with the scene; forget them so they're recreated next level.
    m_AmmoBox = {};
    m_NoclipBox = {};
    m_AICripple = {};

    {
        std::scoped_lock s_Lock(m_ToastMutex);
        m_NpcPickName.clear();
        m_ItemPickName.clear();
        m_CategoryPickName.clear();
        m_OutfitPickName.clear();
    }

    m_Items.clear();
    m_ItemNamesById.clear();
    m_Categories.clear();
    m_CategoryItems.clear();
    m_Outfits.clear();
    m_HasSavedPos = false;

    if (m_Noclip)
        m_NeedMovementReset = true;

    m_Noclip = false;

    if (m_FreeCam) {
        m_FreeCam = false;
        m_OriginalCam = {};

        if (m_CamPausedGame && Globals::GameTimeManager)
            Globals::GameTimeManager->m_bPaused = false;

        m_CamPausedGame = false;
    }

    m_WantFreeCam = false;
    m_ForgeHolding = false; // the level is going away; don't touch its entities
    m_ForgeTarget = {};
    m_ForgeCompanions.clear();
    m_LevelControl = {};
    m_HaveLastPos = false;
    g_MaskDpad = false;
    m_MenuOpen = false;
    m_BlockGameInput = false;
    UpdateInputBlock();

    return { HookAction::Continue() };
}

DEFINE_PLUGIN_DETOUR(DeckMenu, void, ZHM5ItemWeapon_SetBulletsInMagazine, IFirearm* th, int32_t nBullets) {
    if (!m_NoReload)
        return { HookAction::Continue() };

    const auto s_Hitman = SDK()->GetLocalPlayer();

    if (!s_Hitman)
        return { HookAction::Continue() };

    auto* s_Weapon = static_cast<ZHM5ItemWeapon*>(th);

    if (s_Weapon->m_pOwner != s_Hitman.m_entityRef)
        return { HookAction::Continue() };

    if (s_Weapon->m_nBulletsFired == s_Weapon->m_nBulletsToFire)
        s_Weapon->m_nBulletsFired = 0;

    if (nBullets != 0)
        return { HookAction::Continue() };

    // Magazine never empties: put a full mag straight back in.
    p_Hook->CallOriginal(th, s_Weapon->GetMagazineCapacity());
    return { HookAction::Return() };
}

DEFINE_PLUGIN_DETOUR(
    DeckMenu, void, ZHitmanMorphemePostProcessor_UpdateWeaponRecoil, ZHitmanMorphemePostProcessor* th,
    float fDeltaTime, const THashMap<int32_t, int32_t, TDefaultHashMapPolicy<int32_t>>& charboneMap,
    TArrayRef<int32_t> hierarchy
) {
    if (m_NoRecoil)
        return { HookAction::Return() };

    return { HookAction::Continue() };
}

DEFINE_PLUGIN_DETOUR(
    DeckMenu, void, ZHM5WeaponRecoilController_RecoilWeapon, ZHM5WeaponRecoilController* th,
    const TEntityRef<ZHM5ItemWeapon>& rWeapon
) {
    if (!m_NoRecoil)
        return { HookAction::Continue() };

    p_Hook->CallOriginal(th, rWeapon);
    th->m_vRecoil = SVector2(0.f, 0.f);
    return { HookAction::Return() };
}

DEFINE_PLUGIN_DETOUR(DeckMenu, bool, ZHM5ItemWeapon_FireProjectiles, ZHM5ItemWeapon* th, bool bMayStartSound) {
    if (!m_PerfectAim)
        return { HookAction::Continue() };

    const auto s_Hitman = SDK()->GetLocalPlayer();

    if (!s_Hitman || th->m_pOwner != s_Hitman.m_entityRef)
        return { HookAction::Continue() };

    const bool s_Result = p_Hook->CallOriginal(th, bMayStartSound);
    th->m_fPrecisionFactor = 0.f;
    return { HookAction::Return(), s_Result };
}

DEFINE_PLUGIN_DETOUR(DeckMenu, bool, ZHM5ItemWeapon_IsFiring, IFirearm* th) {
    if (!m_RapidFire)
        return { HookAction::Continue() };

    const auto s_Hitman = SDK()->GetLocalPlayer();
    auto* s_Weapon = static_cast<ZHM5ItemWeapon*>(th);

    if (s_Hitman && s_Weapon->m_pOwner == s_Hitman.m_entityRef)
        s_Weapon->m_tLastShootTime = ZGameTime {};

    return { HookAction::Continue() };
}

DEFINE_PLUGIN_DETOUR(DeckMenu, bool, ZActor_YouGotHit, IBaseCharacter* th, const SHitInfo& hitInfo) {
    if (m_OneHitKill)
        static_cast<ZActor*>(th)->m_fCurrentHitPoints = 0.f;

    return { HookAction::Continue() };
}

DEFINE_PLUGIN_DETOUR(
    DeckMenu, void, ZSecuritySystemCameraManager_OnFrameUpdate, ZSecuritySystemCameraManager* th,
    const SGameUpdateEvent& updateEvent
) {
    if (m_Invisible)
        return { HookAction::Return() };

    return { HookAction::Continue() };
}

DEFINE_PLUGIN_DETOUR(
    DeckMenu, void, ZSecuritySystemCamera_FrameUpdate, ZSecuritySystemCamera* th,
    const SGameUpdateEvent& updateEvent
) {
    if (m_Invisible)
        return { HookAction::Return() };

    return { HookAction::Continue() };
}

DEFINE_ZHM_PLUGIN(DeckMenu);
