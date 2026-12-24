#pragma once

// DeckMenu - a controller-driven cheat menu for HITMAN World of Assassination,
// made for the Steam Deck. No keyboard, mouse or trackpad needed.
//
// Open/close : hold LB + RB, then press D-pad Down
// Move       : D-pad Up / Down
// Change     : A (toggle / run), D-pad Left / Right (change values)
// Close      : B (or the open combo again)
//
// While the menu is open the game ignores your controller, so pressing A/B in the
// menu never makes 47 do anything.

#include <atomic>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>

#include "IPluginInterface.h"

#include <Glacier/ZEntity.h>
#include <Glacier/SGameUpdateEvent.h>
#include <Glacier/ZResource.h>
#include <Glacier/ZMath.h>
#include <Glacier/ZString.h>
#include <Glacier/ZObject.h>
#include <Glacier/SSaveGameMetaData.h>

class ZHitman5;
class ZGlobalOutfitKit;
class ZActor;
class ZHM5CrippleBox;
class ZHM5Item;
class ZEvergreenCampaignManager;
struct SSceneInitParameters;
class ZInputAction;

class DeckMenu : public IPluginInterface {
public:
    ~DeckMenu() override;

    void Init() override;
    void OnEngineInitialized() override;
    void OnDrawMenu() override;
    void OnDrawUI(bool p_HasFocus) override;

private:
    enum class EItem {
        Invincible,
        RefillHealth,
        Invisible,
        InfiniteAmmo,
        NoReload,
        NoRecoil,
        PerfectAim,
        RapidFire,
        OneHitKill,
        Noclip,
        GameSpeed,
        StealOutfit,
        ItemsToMe,
        NpcsToMe,
        NpcPick,
        NpcBring,
        NpcGoTo,
        NpcKill,
        NpcRevive,
        KillAll,
        ReviveAll,
        QuickSave,
        QuickLoad,
        WallPierce,
        MoveSpeed,
        SpawnNpc,
        ItemCategory,
        ItemPick,
        SubItems,
        OutfitPick,
        SavePos,
        FixMovement,
        FreeCam,
        SpawnInWorld,
        Forge,
        LoadPos,
        HideBodies,
        KeyHacker,
        SubSelf,
        SubNpcs,
        SubWeapons,
        SubWorld,
        SubFreelancer,
        SubMovement,
        RevealLeader,
        CampaignSeed,
        Count
    };

    enum class EMenu { Main, Self, Movement, Weapons, Npcs, Items, World, Freelancer };

    static const std::vector<EItem>& MenuItems(EMenu p_Menu);
    static const char* MenuTitle(EMenu p_Menu);
    static bool IsSubmenu(EItem p_Item);

    struct SPad {
        uint16_t Buttons = 0;
        int16_t LeftX = 0;
        int16_t LeftY = 0;
        bool Connected = false;
        bool LT = false;
        bool RT = false;
        int16_t RightX = 0;
        int16_t RightY = 0;
        float LTValue = 0.f; // 0..1
        float RTValue = 0.f;
    };

    void OnFrameUpdate(const SGameUpdateEvent& p_UpdateEvent);
    void OnAlwaysUpdate(const SGameUpdateEvent& p_UpdateEvent); // runs even while the game is paused

    // Free camera.
    void EnableFreeCam();
    void DisableFreeCam();
    void UpdateFreeCam(const SPad& p_Pad, uint16_t p_Pressed, float p_RealDelta);

    // Props.
    void SpawnPickedItemInWorld();

    // Forge mode: grab and move objects (BO2-style).
    void UpdateForge(const SPad& p_Pad, uint16_t p_Pressed, float p_RealDelta, bool p_InFreeCam);
    bool ForgeGrab();
    void ForgeRelease();

    bool ReadPad(SPad& p_Pad);
    void HandleMenuInput(const SPad& p_Pad, float p_RealDelta);
    void Activate(EItem p_Item, int p_Direction);
    void ActivateImpl(EItem p_Item, int p_Direction);
    void SetMenuOpen(bool p_Open);
    void SaveSettings();
    std::string m_SavedSignature;
    void LoadSettings();
    void UpdateInputBlock();

    void ApplyPersistentCheats();
    void UpdateNoclip(const SPad& p_Pad, float p_RealDelta);

    void SetInfiniteAmmo(bool p_Enabled);
    void SetNoclip(bool p_Enabled);
    bool SpawnCrippleBox(ZEntityRef& p_Out);
    void ReleaseHelpers(bool p_HitmanValid);
    void FixMovement();
    static void AllowEverythingPublic(ZHM5CrippleBox* p_Box);
    bool SpawnFromFactory(ZEntityRef& p_Out, const ZRuntimeResourceID& p_FactoryId);
    void SyncAICripple();
    void DeleteCrippleBox(ZEntityRef& p_Box);

    void StealNearestOutfit();
    void TeleportItemsToPlayer();
    bool IsConsumable(const ZHM5Item* p_Item);
    void TeleportNpcsToPlayer();
    void SpawnNpc();
    void CycleNpcPick(int p_Direction);
    void MoveNpcToPlayer();
    ZActor* PickedNpc(std::string* p_NameOut = nullptr);
    void TeleportToNpc();
    void KillNpc(bool p_Revive);
    void KillEveryone();
    void ReviveEveryone();
    void DoQuickSave(bool p_Load);
    ZEntityRef GetLevelControl();
    void SetWallPierce(bool p_Enabled, bool p_Quiet = false);
    void UpdateMoveSpeed();
    void LoadItemList();
    void LoadOutfitList();
    void CycleItemPick(int p_Step);
    void CycleCategoryPick(int p_Step);
    std::unordered_set<std::string> LevelItemNames();
    void CycleOutfitPick(int p_Step);
    void GivePickedItem();
    void WearPickedOutfit();
    std::vector<std::pair<ZEntityRef, std::string>> NamedNpcs();
    void HideBodies();
    void GiveDoorTools();
    bool FindRepositoryItems(
        const std::vector<std::string>& p_Needles, std::vector<std::pair<ZRepositoryID, std::string>>& p_Out
    );
    bool GetSpawnTransform(SMatrix& p_Out, float p_Distance);

    std::string ItemLabel(EItem p_Item) const;
    std::string ItemValue(EItem p_Item) const;
    void Toast(const std::string& p_Text);

    DECLARE_PLUGIN_DETOUR(DeckMenu, void, OnClearScene, ZEntitySceneContext* th, bool p_FullyUnloadScene);
    DECLARE_PLUGIN_DETOUR(DeckMenu, ZEvergreenCampaignManager*, ZEvergreenCampaignManager_OnGenerate, ZEvergreenCampaignManager* th);
    DECLARE_PLUGIN_DETOUR(DeckMenu, bool, OnQuickSave, ZSaveSlotManager* th, SSaveGameMetaData& p_MetaData,
        TFnSaveStatusCallback* p_Callback, TArrayRef<uint32_t> p_ResourceIndices);

    void RevealLeader();
    DECLARE_PLUGIN_DETOUR(DeckMenu, bool, ZInputAction_Digital, ZInputAction* th, int32_t controllerId);
    DECLARE_PLUGIN_DETOUR(DeckMenu, float, ZInputAction_Analog, ZInputAction* th, int32_t controllerId);

    DECLARE_PLUGIN_DETOUR(DeckMenu, void, ZHM5ItemWeapon_SetBulletsInMagazine, IFirearm* th, int32_t nBullets);
    DECLARE_PLUGIN_DETOUR(
        DeckMenu, void, ZHitmanMorphemePostProcessor_UpdateWeaponRecoil, ZHitmanMorphemePostProcessor* th,
        float fDeltaTime, const THashMap<int32_t, int32_t, TDefaultHashMapPolicy<int32_t>>& charboneMap,
        TArrayRef<int32_t> hierarchy
    );
    DECLARE_PLUGIN_DETOUR(
        DeckMenu, void, ZHM5WeaponRecoilController_RecoilWeapon, ZHM5WeaponRecoilController* th,
        const TEntityRef<ZHM5ItemWeapon>& rWeapon
    );
    DECLARE_PLUGIN_DETOUR(DeckMenu, bool, ZHM5ItemWeapon_FireProjectiles, ZHM5ItemWeapon* th, bool bMayStartSound);
    DECLARE_PLUGIN_DETOUR(DeckMenu, bool, ZHM5ItemWeapon_IsFiring, IFirearm* th);
    DECLARE_PLUGIN_DETOUR(DeckMenu, bool, ZActor_YouGotHit, IBaseCharacter* th, const SHitInfo& hitInfo);
    DECLARE_PLUGIN_DETOUR(
        DeckMenu, void, ZSecuritySystemCameraManager_OnFrameUpdate, ZSecuritySystemCameraManager* th,
        const SGameUpdateEvent& updateEvent
    );
    DECLARE_PLUGIN_DETOUR(
        DeckMenu, void, ZSecuritySystemCamera_FrameUpdate, ZSecuritySystemCamera* th,
        const SGameUpdateEvent& updateEvent
    );

    // XInput, loaded at runtime so we don't depend on a specific xinput DLL.
    using XInputGetStateFn = unsigned long(__stdcall*)(unsigned long, void*);
    XInputGetStateFn m_XInputGetState = nullptr;
    int m_PadIndex = 0;

    // Menu state.
    std::atomic<bool> m_MenuOpen = false;
    std::atomic<int> m_Selected = 0;
    std::atomic<EMenu> m_Menu = EMenu::Main;
    int m_MainSelected = 0; // where to return to when backing out of a submenu

    // Animation state (render thread only, except the pop counter).
    std::atomic<int> m_PopCounter = 0;   // bumped when a toggle/action fires
    std::atomic<int> m_PopItem = -1;     // which EItem it was
    int m_SeenPopCounter = 0;
    float m_PopTime = 1.f;
    float m_OpenAnim = 0.f;              // 0 = hidden, 1 = fully open
    float m_SubTime = 10.f;              // seconds since the current list appeared
    bool m_WasOpen = false;
    float m_HighlightY = -1.f;
    float m_HighlightH = 1.f;            // highlight height in rows (2 on pickers)           // smoothed selection bar position (row units)
    float m_Pulse = 0.f;                 // running clock for pulsing
    float m_ToastAnim = 0.f;
    EMenu m_DrawnMenu = EMenu::Main;
    bool m_BlockGameInput = false; // stays on after closing until all buttons are let go
    bool m_DisabledInputManager = false;
    bool m_PatchedOnOpen = false;
    void* m_SelfModule = nullptr;
    bool m_WasInvisible = false;
    void* m_LastHitman = nullptr;
    float m_AliveTime = 0.f;
    bool m_NeedMovementReset = false;  // 47 died / level reset while flying

    std::atomic<bool> m_FreeCam = false;
    bool m_WantFreeCam = false;        // requested from the menu, started next frame
    ZEntityRef m_OriginalCam;
    float4 m_CamPos {};
    float m_CamYaw = 0.f;
    float m_CamPitch = 0.f;
    bool m_CamPausedGame = false;
    uint16_t m_FreeCamPrevButtons = 0;

    std::atomic<bool> m_Forge = false;
    std::atomic<bool> m_ForgeHolding = false;
    ZEntityRef m_ForgeTarget;          // the spatial entity being moved
    float m_ForgeDistance = 3.f;
    float m_ForgeYaw = 0.f;            // extra spin added with D-pad left/right
    float m_ForgeCamYawAtGrab = 0.f;
    SMatrix m_ForgeStartRot {};        // object's rotation when grabbed
    bool m_ForgePrevLT = false;

    // Separate collision pieces found sitting inside the grabbed object (desks, vaults, ...),
    // carried along with it.
    struct SCompanion {
        ZEntityRef Entity;
        SMatrix Start;
    };

    std::vector<SCompanion> m_ForgeCompanions;

    // Freelancer.
    int m_SeedMode = 0;           // 0 = game picks, 1 = random new each campaign, 2 = repeat last campaign
    int m_LastSeed = 0;
    bool m_HaveLastSeed = false;
    ZEntityRef m_LevelControl;      // game entity that does quick save / quick load
    bool m_WallPierce = false;
    bool m_WantWallPierce = false;  // restored from settings; applied once a level's data is loaded
    int m_MoveSpeedIndex = 0;      // index into c_MoveSpeeds (1x)
    bool m_HaveLastPos = false;
    float4 m_LastPos {};
    std::vector<std::pair<ZRepositoryID, ZDynamicObject>> m_OriginalAmmoConfigs;
    float m_LastRealDelta = 0.f;
    uint16_t m_PrevButtons = 0;
    bool m_PrevLT = false;
    bool m_PrevRT = false;
    float m_RepeatTimer = 0.f;
    float m_RepeatHeld = 0.f;      // how long a D-pad direction has been held (for faster scrolling)
    uint16_t m_RepeatButton = 0;

    // Toast (small message at the top of the screen).
    std::mutex m_ToastMutex;
    std::string m_ToastText;
    float m_ToastTimeLeft = 0.f;
    bool m_ShownWelcome = false;

    // Cheat toggles.
    bool m_Invincible = false;
    bool m_Invisible = false;
    bool m_InfiniteAmmo = false;
    bool m_NoReload = false;
    bool m_NoRecoil = false;
    bool m_PerfectAim = false;
    bool m_RapidFire = false;
    bool m_OneHitKill = false;
    bool m_Noclip = false;
    std::string m_NpcPickName;      // guarded by m_ToastMutex (read by the render thread)
    std::string m_ItemPickName;     // guarded by m_ToastMutex
    std::string m_OutfitPickName;   // guarded by m_ToastMutex
    // One entry per item name. Many items exist twice in the game's data (a story version and a
    // Freelancer version). The story version is used; a Freelancer-only item uses its one ID.
    struct SItem {
        ZRepositoryID Id;
        std::string Name;
        int Category;
        bool HasStandard = false;  // Id is the story version
    };

    std::vector<SItem> m_Items;
    std::unordered_map<ZRepositoryID, std::string> m_ItemNamesById; // every item variant, lowercase name
    std::vector<std::string> m_Categories;      // categories that actually have items
    std::vector<int> m_CategoryItems;           // indices into m_Items for the current category
    int m_CategoryIndex = 0;
    int m_ItemIndex = 0;                        // index into m_CategoryItems
    std::string m_CategoryPickName;             // guarded by m_ToastMutex
    struct SOutfit {
        TEntityRef<ZGlobalOutfitKit> Kit;
        int Charset;
        int Variation;
        std::string Name;
    };

    std::vector<SOutfit> m_Outfits;
    SOutfit m_StartOutfit {};   // what 47 wore when the level started
    int m_OutfitIndex = 0;
    bool m_HasSavedPos = false;
    SMatrix m_SavedPos = {};
    int m_SpeedIndex = 2; // index into c_Speeds, 1.0x

    SMatrix m_NoclipPosition = {};
    ZEntityRef m_AmmoBox;
    ZEntityRef m_NoclipBox;
    ZEntityRef m_AICripple; // god mode + invisibility pins
};

DECLARE_ZHM_PLUGIN(DeckMenu)
