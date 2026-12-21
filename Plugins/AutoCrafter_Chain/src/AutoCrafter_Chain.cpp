#define NOMINMAX
#include "imgui.h"
#include "PluginSDK.h"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using json = nlohmann::json;
using namespace std::chrono_literals;

namespace {

constexpr int kPlayerInventoryId = 1;
constexpr int kMaximumStageAttempts = 500;
constexpr int kMaximumStageCount = 32;
constexpr int kMaximumTargets = 60;
constexpr int kModifierControl = 1;
constexpr int kModifierAlt = 2;
constexpr int kModifierShift = 4;
constexpr int kKeyCaptureNone = 0;
constexpr int kKeyCaptureOpen = 1;
constexpr int kKeyCaptureStop = 2;
constexpr int kKeyCaptureSelectArea = 3;
constexpr int kKeyCaptureCancelArea = 4;
constexpr int kKeyCaptureAddItem = 5;
constexpr int kKeyCaptureRemoveItem = 6;
constexpr int kKeyCaptureStart = 7;
constexpr int kStepActionNext = 0;
constexpr int kStepActionRepeat = 1;
constexpr int kStepActionGoTo = 2;
constexpr int kStepActionFinish = 3;
constexpr int kStepActionStop = 4;

struct Slot {
    int x = 0;
    int y = 0;
    std::string path;
    std::string baseTypeName;
    std::string uniqueName;
    int itemLevel = 0;
    int rarity = 0;
};

struct Goal {
    std::string description;
    std::string statKey;
    std::string modId;
    float minimumValue0 = 0.0f;
    float minimumValue1 = 0.0f;
};

struct CraftStep {
    std::string name;
    std::string currencyName;
    std::string currencyPath;
    int maximumAttempts = 0;
    bool applyOnce = false;
    int successAction = kStepActionNext;
    int successTargetIndex = -1;
    int failureAction = kStepActionStop;
    int failureTargetIndex = -1;
    std::vector<Goal> goals;
};

struct CraftChain {
    int inventoryId = kPlayerInventoryId;
    int craftSpeed = 7;
    int rerollTimeoutMs = 800;
    int emergencyStopKey = VK_ESCAPE;
    std::vector<CraftStep> steps;
    int skippedSteps = 0;
};

struct CraftConfigResult {
    CraftChain chain;
    std::string error;
};

struct ModWeight {
    std::string name;
    std::string id;
    int weight = 0;
    int minimumItemLevel = 1;
};

struct SelectionTemplate {
    std::string name;
    int mode = 0;
    int slotX = 0;
    int slotY = 0;
    std::vector<Slot> selectedSlots;
    std::vector<CraftStep> steps;
};

bool ReadInteger(const json& value, const char* key, int& result) {
    if (!value.is_object() || !value.contains(key) || !value[key].is_number_integer()) {
        return false;
    }
    result = value[key].get<int>();
    return true;
}

float ReadFloat(const json& value, const char* key) {
    if (!value.is_object() || !value.contains(key) || !value[key].is_number()) {
        return 0.0f;
    }
    return value[key].get<float>();
}

std::string ReadString(const json& value, const char* key) {
    if (!value.is_object() || !value.contains(key) || !value[key].is_string()) {
        return {};
    }
    return value[key].get<std::string>();
}

bool ReadBoolean(const json& value, const char* key, bool& result) {
    if (!value.is_object() || !value.contains(key) || !value[key].is_boolean()) {
        return false;
    }
    result = value[key].get<bool>();
    return true;
}

CraftStep ReadCraftStep(const json& value, size_t index, bool& unsupportedGoal) {
    CraftStep step;
    step.name = ReadString(value, "name");
    if (step.name.empty()) step.name = "Шаг " + std::to_string(index + 1);
    step.currencyName = ReadString(value, "currencyName");
    step.currencyPath = ReadString(value, "currencyPath");
    ReadInteger(value, value.contains("maximumAttempts") ? "maximumAttempts" : "maxCurrency",
                step.maximumAttempts);
    step.maximumAttempts = std::clamp(step.maximumAttempts, 0, kMaximumStageAttempts);
    ReadBoolean(value, "applyOnce", step.applyOnce);
    ReadInteger(value, "successAction", step.successAction);
    ReadInteger(value, "successTargetIndex", step.successTargetIndex);
    ReadInteger(value, "failureAction", step.failureAction);
    ReadInteger(value, "failureTargetIndex", step.failureTargetIndex);

    const char* goalArrayKey = value.contains("goals") ? "goals" : "targetMods";
    if (value.contains(goalArrayKey) && value[goalArrayKey].is_array()) {
        for (const json& target : value[goalArrayKey]) {
            Goal goal;
            goal.description = ReadString(target, "description");
            goal.statKey = ReadString(target, "key");
            goal.modId = ReadString(target, "family");
            if (goal.modId.empty()) goal.modId = ReadString(target, "modId");
            goal.minimumValue0 = ReadFloat(target, "v0");
            goal.minimumValue1 = ReadFloat(target, "v1");
            if (goal.statKey.empty() && goal.modId.empty()) continue;
            if (ReadFloat(target, "v2") != 0.0f || ReadFloat(target, "v3") != 0.0f) {
                unsupportedGoal = true;
                break;
            }
            step.goals.push_back(std::move(goal));
        }
    }
    return step;
}

json CraftStepToJson(const CraftStep& step) {
    json goals = json::array();
    for (const Goal& goal : step.goals) {
        goals.push_back({
            {"description", goal.description}, {"key", goal.statKey},
            {"modId", goal.modId}, {"v0", goal.minimumValue0},
            {"v1", goal.minimumValue1}
        });
    }
    return json{
        {"name", step.name}, {"currencyName", step.currencyName},
        {"currencyPath", step.currencyPath},
        {"maximumAttempts", step.maximumAttempts}, {"applyOnce", step.applyOnce},
        {"successAction", step.successAction},
        {"successTargetIndex", step.successTargetIndex},
        {"failureAction", step.failureAction},
        {"failureTargetIndex", step.failureTargetIndex},
        {"goals", std::move(goals)}
    };
}

CraftConfigResult LoadCraftChain(const std::filesystem::path& path) {
    CraftConfigResult result;
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        result.error = "Не найден файл цепочки крафта.";
        return result;
    }

    try {
        const json root = json::parse(input);
        ReadInteger(root, "inventoryId", result.chain.inventoryId);
        ReadInteger(root, "craftSpeed", result.chain.craftSpeed);
        ReadInteger(root, "rerollTimeoutMs", result.chain.rerollTimeoutMs);
        ReadInteger(root, "emergencyStopKey", result.chain.emergencyStopKey);

        const bool editableChain = root.contains("steps") && root["steps"].is_array();
        const char* listKey = editableChain ? "steps" : "tabs";
        if (!root.contains(listKey) || !root[listKey].is_array()) {
            result.error = "В файле цепочки нет списка шагов.";
            return result;
        }

        size_t stepIndex = 0;
        for (const json& value : root[listKey]) {
            if (result.chain.steps.size() >= kMaximumStageCount) {
                result.error = "В цепочке слишком много шагов.";
                result.chain.steps.clear();
                return result;
            }

            bool unsupportedGoal = false;
            CraftStep step = ReadCraftStep(value, stepIndex++, unsupportedGoal);

            if (unsupportedGoal || step.currencyPath.empty() ||
                (!step.applyOnce && (step.maximumAttempts <= 0 || step.goals.empty()))) {
                ++result.chain.skippedSteps;
                continue;
            }
            step.successAction = std::clamp(step.successAction, kStepActionNext, kStepActionStop);
            step.failureAction = std::clamp(step.failureAction, kStepActionNext, kStepActionStop);
            result.chain.steps.push_back(std::move(step));
        }

        if (result.chain.steps.empty()) {
            result.error = "В цепочке нет шагов с валютой и условиями либо однократным действием.";
        }
        result.chain.inventoryId = std::clamp(result.chain.inventoryId, 1, 10000);
        result.chain.craftSpeed = std::clamp(result.chain.craftSpeed, 1, 20);
        result.chain.rerollTimeoutMs = std::clamp(result.chain.rerollTimeoutMs, 100, 10000);
        if (result.chain.emergencyStopKey <= 0 || result.chain.emergencyStopKey > 255) {
            result.chain.emergencyStopKey = VK_ESCAPE;
        }
        for (CraftStep& step : result.chain.steps) {
            if (step.successTargetIndex < 0 ||
                step.successTargetIndex >= static_cast<int>(result.chain.steps.size())) {
                step.successTargetIndex = -1;
            }
            if (step.failureTargetIndex < 0 ||
                step.failureTargetIndex >= static_cast<int>(result.chain.steps.size())) {
                step.failureTargetIndex = -1;
            }
            if ((step.successAction == kStepActionGoTo && step.successTargetIndex < 0) ||
                (step.failureAction == kStepActionGoTo && step.failureTargetIndex < 0)) {
                result.chain.steps.clear();
                result.error = "В переходе цепочки указан несуществующий шаг.";
                return result;
            }
        }
    } catch (const std::exception& exception) {
        result.error = std::string("Ошибка чтения цепочки крафта: ") + exception.what();
    }
    return result;
}

bool HasGoal(const PluginSDK::ItemMods& itemMods, const Goal& goal) {
    for (const PluginSDK::Mod& mod : itemMods.ExplicitMods) {
        const bool identityMatches =
            (!goal.statKey.empty() && mod.StatKey == goal.statKey) ||
            (!goal.modId.empty() && mod.Id == goal.modId);
        const bool value0Matches = goal.minimumValue0 == 0.0f ||
            mod.Value0 >= goal.minimumValue0;
        const bool value1Matches = goal.minimumValue1 == 0.0f ||
            mod.Value1 >= goal.minimumValue1;
        if (identityMatches && value0Matches && value1Matches) {
            return true;
        }
    }
    return false;
}

bool HasAllGoals(const PluginSDK::InventoryService& inventory, uintptr_t itemAddress,
                 const std::vector<Goal>& goals) {
    if (goals.empty()) {
        return false;
    }
    const PluginSDK::ItemMods itemMods = inventory.ReadItemMods(itemAddress);
    if (!itemMods.Valid) {
        return false;
    }
    return std::all_of(goals.begin(), goals.end(), [&itemMods](const Goal& goal) {
        return HasGoal(itemMods, goal);
    });
}

const PluginSDK::InventoryItem* FindItemAt(const PluginSDK::Inventory& inventory,
                                            int cellX, int cellY) {
    for (const PluginSDK::InventoryItem& item : inventory.Items) {
        const bool coversX = cellX >= item.SlotX && cellX < item.SlotX + std::max(item.Width, 1);
        const bool coversY = cellY >= item.SlotY && cellY < item.SlotY + std::max(item.Height, 1);
        if (coversX && coversY) {
            return &item;
        }
    }
    return nullptr;
}

Slot MakeSlot(const PluginSDK::InventoryItem& item) {
    return { item.SlotX, item.SlotY, item.Path, item.BaseTypeName,
             item.UniqueName, item.ItemLevel, item.Rarity };
}

std::string ItemTagFromPath(const std::string& path) {
    std::string lowerPath = path;
    std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
        [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
    const std::pair<const char*, const char*> tags[] = {
        {"waystone", "Map"}, {"/maps/", "Map"}, {"/map", "Map"},
        {"quarterstaff", "Quarterstaff"}, {"quarterstaves", "Quarterstaff"},
        {"sword", "Sword"}, {"bow", "Bow"}, {"axe", "Axe"}, {"mace", "Mace"},
        {"staff", "Staff"}, {"staves", "Staff"}, {"wand", "Wand"},
        {"claw", "Claw"}, {"dagger", "Dagger"}, {"spear", "Spear"},
        {"shield", "Shield"}, {"bodyarmour", "Body Armour"},
        {"helmet", "Helmet"}, {"boots", "Boots"}, {"gloves", "Gloves"},
        {"ring", "Ring"}, {"amulet", "Amulet"}, {"belt", "Belt"},
        {"flask", "Flask"}, {"jewel", "Jewel"}
    };
    for (const auto& [pathPart, label] : tags) {
        if (lowerPath.find(pathPart) != std::string::npos) return label;
    }
    return {};
}

bool IsCurrencyItem(const PluginSDK::InventoryItem& item) {
    return item.IsCurrency || item.Path.find("/Currency/") != std::string::npos;
}

bool Intersects(float leftA, float topA, float rightA, float bottomA,
                float leftB, float topB, float rightB, float bottomB) {
    return leftA < rightB && rightA > leftB && topA < bottomB && bottomA > topB;
}

bool IsKeyDown(int virtualKey) {
    return virtualKey > 0 && (GetAsyncKeyState(virtualKey) & 0x8000) != 0;
}

bool IsModifierKey(int virtualKey) {
    return virtualKey == VK_CONTROL || virtualKey == VK_LCONTROL ||
        virtualKey == VK_RCONTROL || virtualKey == VK_MENU ||
        virtualKey == VK_LMENU || virtualKey == VK_RMENU ||
        virtualKey == VK_SHIFT || virtualKey == VK_LSHIFT ||
        virtualKey == VK_RSHIFT;
}

int CurrentModifierMask() {
    int modifiers = 0;
    if (IsKeyDown(VK_CONTROL)) modifiers |= kModifierControl;
    if (IsKeyDown(VK_MENU)) modifiers |= kModifierAlt;
    if (IsKeyDown(VK_SHIFT)) modifiers |= kModifierShift;
    return modifiers;
}

bool IsHotkeyDown(int virtualKey, int modifiers) {
    if (virtualKey != 0 && !IsKeyDown(virtualKey)) {
        return false;
    }
    if ((modifiers & kModifierControl) && !IsKeyDown(VK_CONTROL)) return false;
    if ((modifiers & kModifierAlt) && !IsKeyDown(VK_MENU)) return false;
    if ((modifiers & kModifierShift) && !IsKeyDown(VK_SHIFT)) return false;
    return virtualKey != 0 || modifiers != 0;
}

int FindPressedNonModifierKey() {
    for (int virtualKey = 8; virtualKey <= 254; ++virtualKey) {
        if (virtualKey == VK_LWIN || virtualKey == VK_RWIN ||
            IsModifierKey(virtualKey)) {
            continue;
        }
        if (IsKeyDown(virtualKey)) {
            return virtualKey;
        }
    }
    return 0;
}

bool IsAnyKeyboardKeyDown() {
    return CurrentModifierMask() != 0 || FindPressedNonModifierKey() != 0;
}

std::string VirtualKeyName(int virtualKey) {
    if (virtualKey == 0) return "нет";
    if (virtualKey >= 'A' && virtualKey <= 'Z') {
        return std::string(1, static_cast<char>(virtualKey));
    }
    if (virtualKey >= '0' && virtualKey <= '9') {
        return std::string(1, static_cast<char>(virtualKey));
    }
    if (virtualKey >= VK_F1 && virtualKey <= VK_F24) {
        return "F" + std::to_string(virtualKey - VK_F1 + 1);
    }
    switch (virtualKey) {
    case VK_ESCAPE: return "Esc";
    case VK_SPACE: return "Space";
    case VK_TAB: return "Tab";
    case VK_RETURN: return "Enter";
    case VK_BACK: return "Backspace";
    case VK_DELETE: return "Delete";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_PRIOR: return "Page Up";
    case VK_NEXT: return "Page Down";
    default: return "VK " + std::to_string(virtualKey);
    }
}

std::string HotkeyName(int virtualKey, int modifiers) {
    std::string label;
    if (modifiers & kModifierControl) label += "Ctrl + ";
    if (modifiers & kModifierAlt) label += "Alt + ";
    if (modifiers & kModifierShift) label += "Shift + ";
    if (virtualKey != 0) label += VirtualKeyName(virtualKey);
    else if (!label.empty()) label.resize(label.size() - 3);
    else label = "не задано";
    return label;
}

bool ClickAt(HWND gameWindow, float clientX, float clientY,
             DWORD buttonDown, DWORD buttonUp) {
    if (!gameWindow || !IsWindow(gameWindow) ||
        GetForegroundWindow() != gameWindow) {
        return false;
    }
    POINT screenPoint{ static_cast<LONG>(std::lround(clientX)),
                       static_cast<LONG>(std::lround(clientY)) };
    if (!ClientToScreen(gameWindow, &screenPoint) ||
        !SetCursorPos(screenPoint.x, screenPoint.y)) {
        return false;
    }

    if (GetForegroundWindow() != gameWindow) {
        return false;
    }

    INPUT events[2]{};
    events[0].type = INPUT_MOUSE;
    events[0].mi.dwFlags = buttonDown;
    events[1].type = INPUT_MOUSE;
    events[1].mi.dwFlags = buttonUp;
    return SendInput(2, events, sizeof(INPUT)) == 2;
}

} // namespace

class AutoCrafterChain final : public PluginSDK::Plugin {
public:
    const char* GetName() const override { return "AutoCrafter-Chain"; }

    void OnEnable(bool) override {
        BindImGui();
        LoadSettings();
        LoadTemplates();
        LoadModWeights();
        const CraftConfigResult loaded = LoadCraftChain(HostCraftConfigPath());
        m_inventoryId = loaded.chain.inventoryId;
        m_editableChain = LoadEditableCraftChain();
        m_selectedStep = m_editableChain.steps.empty() ? -1 : 0;
        if (!m_hasStopHotkeySetting && loaded.chain.emergencyStopKey > 0 &&
            loaded.chain.emergencyStopKey <= 255) {
            m_stopHotkeyKey.store(loaded.chain.emergencyStopKey);
            m_stopHotkeyModifiers.store(0);
        }
        SetStatus("Выберите один предмет по ячейке или задайте область группы.");
    }

    void OnDisable() override {
        m_cancelRequested.store(true);
        if (m_worker.joinable()) {
            m_worker.join();
        }
        m_running.store(false);
        m_selectingArea = false;
        m_craftWindowOpen = false;
        ctx()->Overlay.SetWantsOverlayInput(false);
        SaveSettings();
    }

    void DrawSettings() override {
        BindImGui();
        UpdateHotkeyCapture();
        if (!ImGui::BeginTabBar("##AutoCrafterChainTabs")) return;

        if (ImGui::BeginTabItem("Как пользоваться")) {
            DrawHelpTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Настройки")) {
            DrawSettingsTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Шаблоны")) {
            DrawTemplatesTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("История")) {
            DrawHistoryTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Шансы модов")) {
            DrawModWeightsTab();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }

    void DrawUI() override {
        BindImGui();
        RefreshSelectionGrid();
        if (!m_running.load()) {
            std::lock_guard<std::mutex> lock(m_targetMutex);
            m_activeCraftTargets.clear();
        }

        const bool openHotkeyDown = IsHotkeyDown(m_openHotkeyKey, m_openHotkeyModifiers);
        if (openHotkeyDown && !m_openHotkeyWasDown && !m_selectingArea &&
            !m_running.load() && m_keyCaptureTarget == kKeyCaptureNone &&
            ctx()->Game.GetState() == PluginSDK::GameState::InGame &&
            ctx()->Game.IsForeground()) {
            OpenCraftWindowForHoveredItem();
        }
        m_openHotkeyWasDown = openHotkeyDown;

        const bool hotkeysEnabled = m_keyCaptureTarget == kKeyCaptureNone &&
            ctx()->Game.GetState() == PluginSDK::GameState::InGame &&
            ctx()->Game.IsForeground();
        const bool selectAreaDown = hotkeysEnabled && IsHotkeyDown(m_selectAreaHotkeyKey, 0);
        const bool cancelAreaDown = hotkeysEnabled && IsHotkeyDown(m_cancelAreaHotkeyKey, 0);
        const bool addItemDown = hotkeysEnabled && IsHotkeyDown(m_addItemHotkeyKey, 0);
        const bool removeItemDown = hotkeysEnabled && IsHotkeyDown(m_removeItemHotkeyKey, 0);
        const bool startCraftDown = hotkeysEnabled && IsHotkeyDown(m_startHotkeyKey, 0);
        if (selectAreaDown && !m_selectAreaHotkeyWasDown && !m_running.load()) {
            m_selectingArea = true;
            m_draggingArea = false;
            ctx()->Overlay.SetWantsOverlayInput(true);
            SetStatus("Перетащите область по инвентарю.");
        }
        if (cancelAreaDown && !m_cancelAreaHotkeyWasDown && m_selectingArea) {
            m_selectingArea = false;
            m_draggingArea = false;
            ctx()->Overlay.SetWantsOverlayInput(false);
            SetStatus("Выбор области отменён.");
        }
        if (addItemDown && !m_addItemHotkeyWasDown && !m_running.load()) {
            AddHoveredItemToSelection();
        }
        if (removeItemDown && !m_removeItemHotkeyWasDown && !m_running.load()) {
            RemoveHoveredItemFromSelection();
        }
        if (startCraftDown && !m_startHotkeyWasDown && !m_running.load()) {
            StartFromCurrentMode();
        }
        m_selectAreaHotkeyWasDown = selectAreaDown;
        m_cancelAreaHotkeyWasDown = cancelAreaDown;
        m_addItemHotkeyWasDown = addItemDown;
        m_removeItemHotkeyWasDown = removeItemDown;
        m_startHotkeyWasDown = startCraftDown;

        const bool stopHotkeyDown = IsStopHotkeyDown();
        if (stopHotkeyDown && !m_stopHotkeyWasDown) {
            if (m_selectingArea) {
                m_selectingArea = false;
                m_draggingArea = false;
                SetStatus("Выбор области отменён.");
            } else if (m_craftWindowOpen && !m_running.load()) {
                m_craftWindowOpen = false;
                m_craftWindowTargetValid = false;
            }
        }
        m_stopHotkeyWasDown = stopHotkeyDown;

        const bool wantsInput = m_selectingArea || m_craftWindowOpen;
        ctx()->Overlay.SetWantsOverlayInput(wantsInput);
        if (!wantsInput && !HasSelectionToOutline()) return;

        ImGuiIO& io = ImGui::GetIO();
        ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
            ImGuiWindowFlags_NoBackground;
        ImGui::Begin("##AutoCrafterChainArea", nullptr, flags);
        ImGui::InvisibleButton("##AutoCrafterChainCanvas", io.DisplaySize);

        ImDrawList* drawList = ImGui::GetWindowDrawList();
        DrawSelectionOutlines(drawList);
        const ImVec2 mouse = io.MousePos;
        if (m_selectingArea && !m_running.load()) {
            const char* instruction = m_selectionGrid.Grid.Valid
                ? "Перетащите рамку по сетке инвентаря. Отпустите кнопку мыши для подтверждения."
                : "Откройте инвентарь персонажа для выбора области.";
            drawList->AddText(ImVec2(24.0f, 24.0f), IM_COL32(255, 255, 255, 255), instruction);

            if (m_selectionGrid.Grid.Valid && ImGui::IsItemHovered() &&
                ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                m_areaStart = mouse;
                m_areaEnd = mouse;
                m_draggingArea = true;
            }
            if (m_draggingArea && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                m_areaEnd = mouse;
            }
            if (m_draggingArea) {
                drawList->AddRectFilled(m_areaStart, m_areaEnd, IM_COL32(60, 170, 255, 45));
                drawList->AddRect(m_areaStart, m_areaEnd, IM_COL32(90, 190, 255, 255), 0.0f, 0, 2.0f);
            }
            if (m_draggingArea && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                m_areaEnd = mouse;
                FinishAreaSelection();
            }
        }

        ImGui::End();
        ImGui::PopStyleVar();

        if (m_craftWindowOpen) {
            DrawCraftWindow();
        }
    }

    void SaveSettings() override {
        try {
            const std::filesystem::path path = SettingsPath();
            std::filesystem::create_directories(path.parent_path());
            const json settings{
                {"mode", m_mode},
                {"slotX", m_slotX},
                {"slotY", m_slotY},
                {"openHotkeyKey", m_openHotkeyKey},
                {"openHotkeyModifiers", m_openHotkeyModifiers},
                {"stopHotkeyKey", m_stopHotkeyKey.load()},
                {"stopHotkeyModifiers", m_stopHotkeyModifiers.load()},
                {"selectAreaHotkeyKey", m_selectAreaHotkeyKey},
                {"cancelAreaHotkeyKey", m_cancelAreaHotkeyKey},
                {"addItemHotkeyKey", m_addItemHotkeyKey},
                {"removeItemHotkeyKey", m_removeItemHotkeyKey},
                {"startHotkeyKey", m_startHotkeyKey}
            };
            std::ofstream output(path, std::ios::binary | std::ios::trunc);
            if (output) {
                output << settings.dump(2);
            }
        } catch (...) {
            // Settings are optional. Keep the plugin usable if the profile is read-only.
        }
    }

    bool WantsOverlay() const override { return true; }

private:
    void BindImGui() const {
        if (ctx() && ctx()->ImGuiContext) {
            ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx()->ImGuiContext));
        }
    }

    std::filesystem::path SettingsPath() const {
        return DirectoryPath() / L"settings.json";
    }

    std::filesystem::path HostCraftConfigPath() const {
        return DirectoryPath().parent_path().parent_path() /
            L"Configs" / L"auto_craft" / L"config.json";
    }

    std::filesystem::path CraftChainPath() const {
        return DirectoryPath() / L"chain.json";
    }

    CraftConfigResult LoadCurrentCraftChain() const {
        std::error_code error;
        if (std::filesystem::exists(CraftChainPath(), error) && !error) {
            return LoadCraftChain(CraftChainPath());
        }
        return LoadCraftChain(HostCraftConfigPath());
    }

    CraftChain LoadEditableCraftChain() const {
        std::error_code filesystemError;
        if (!std::filesystem::exists(CraftChainPath(), filesystemError) || filesystemError) {
            return LoadCurrentCraftChain().chain;
        }
        try {
            std::ifstream input(CraftChainPath(), std::ios::binary);
            const json root = json::parse(input);
            CraftChain chain;
            ReadInteger(root, "inventoryId", chain.inventoryId);
            ReadInteger(root, "craftSpeed", chain.craftSpeed);
            ReadInteger(root, "rerollTimeoutMs", chain.rerollTimeoutMs);
            ReadInteger(root, "emergencyStopKey", chain.emergencyStopKey);
            const char* listKey = root.contains("steps") ? "steps" : "tabs";
            if (root.contains(listKey) && root[listKey].is_array()) {
                size_t index = 0;
                for (const json& value : root[listKey]) {
                    if (chain.steps.size() >= kMaximumStageCount) break;
                    bool unsupported = false;
                    chain.steps.push_back(ReadCraftStep(value, index++, unsupported));
                }
            }
            chain.inventoryId = std::clamp(chain.inventoryId, 1, 10000);
            chain.craftSpeed = std::clamp(chain.craftSpeed, 1, 20);
            chain.rerollTimeoutMs = std::clamp(chain.rerollTimeoutMs, 100, 10000);
            return chain;
        } catch (...) {
            return {};
        }
    }

    bool SaveCurrentCraftChain() {
        try {
            json steps = json::array();
            for (const CraftStep& step : m_editableChain.steps) {
                steps.push_back(CraftStepToJson(step));
            }
            const std::filesystem::path path = CraftChainPath();
            std::filesystem::create_directories(path.parent_path());
            std::ofstream output(path, std::ios::binary | std::ios::trunc);
            if (!output) return false;
            output << json{
                {"inventoryId", m_editableChain.inventoryId},
                {"craftSpeed", m_editableChain.craftSpeed},
                {"rerollTimeoutMs", m_editableChain.rerollTimeoutMs},
                {"emergencyStopKey", m_editableChain.emergencyStopKey},
                {"steps", std::move(steps)}
            }.dump(2);
            return static_cast<bool>(output);
        } catch (...) {
            return false;
        }
    }

    std::filesystem::path TemplatesPath() const {
        return DirectoryPath() / L"templates.json";
    }

    std::filesystem::path ModWeightsPath() const {
        return DirectoryPath() / L"mod_weights.json";
    }

    void LoadSettings() {
        try {
            std::ifstream input(SettingsPath(), std::ios::binary);
            if (!input) {
                return;
            }
            const json settings = json::parse(input);
            if (settings.contains("mode") && settings["mode"].is_number_integer()) {
                m_mode = std::clamp(settings["mode"].get<int>(), 0, 1);
            }
            if (settings.contains("slotX") && settings["slotX"].is_number_integer()) {
                m_slotX = std::max(0, settings["slotX"].get<int>());
            }
            if (settings.contains("slotY") && settings["slotY"].is_number_integer()) {
                m_slotY = std::max(0, settings["slotY"].get<int>());
            }
            if (settings.contains("openHotkeyKey") && settings["openHotkeyKey"].is_number_integer()) {
                m_openHotkeyKey = std::clamp(settings["openHotkeyKey"].get<int>(), 0, 255);
            }
            if (settings.contains("openHotkeyModifiers") && settings["openHotkeyModifiers"].is_number_integer()) {
                m_openHotkeyModifiers = settings["openHotkeyModifiers"].get<int>() & 7;
            }
            if (settings.contains("stopHotkeyKey") && settings["stopHotkeyKey"].is_number_integer()) {
                m_stopHotkeyKey.store(std::clamp(settings["stopHotkeyKey"].get<int>(), 0, 255));
                m_hasStopHotkeySetting = true;
            }
            if (settings.contains("stopHotkeyModifiers") && settings["stopHotkeyModifiers"].is_number_integer()) {
                m_stopHotkeyModifiers.store(settings["stopHotkeyModifiers"].get<int>() & 7);
            }
            ReadInteger(settings, "selectAreaHotkeyKey", m_selectAreaHotkeyKey);
            ReadInteger(settings, "cancelAreaHotkeyKey", m_cancelAreaHotkeyKey);
            ReadInteger(settings, "addItemHotkeyKey", m_addItemHotkeyKey);
            ReadInteger(settings, "removeItemHotkeyKey", m_removeItemHotkeyKey);
            ReadInteger(settings, "startHotkeyKey", m_startHotkeyKey);
        } catch (...) {
            SetStatus("Настройки выбора повреждены. Будут использованы значения по умолчанию.");
        }
    }

    void LoadTemplates() {
        try {
            std::ifstream input(TemplatesPath(), std::ios::binary);
            if (!input) return;
            const json root = json::parse(input);
            if (!root.contains("templates") || !root["templates"].is_array()) return;
            for (const json& value : root["templates"]) {
                if (!value.is_object()) continue;
                SelectionTemplate entry;
                entry.name = ReadString(value, "name");
                int mode = 0;
                ReadInteger(value, "mode", mode);
                entry.mode = std::clamp(mode, 0, 1);
                ReadInteger(value, "slotX", entry.slotX);
                ReadInteger(value, "slotY", entry.slotY);
                if (value.contains("steps") && value["steps"].is_array()) {
                    size_t stepIndex = 0;
                    for (const json& stepValue : value["steps"]) {
                        bool unsupported = false;
                        entry.steps.push_back(ReadCraftStep(stepValue, stepIndex++, unsupported));
                    }
                }
                if (value.contains("selectedSlots") && value["selectedSlots"].is_array()) {
                    for (const json& slotValue : value["selectedSlots"]) {
                        Slot slot;
                        ReadInteger(slotValue, "x", slot.x);
                        ReadInteger(slotValue, "y", slot.y);
                        slot.path = ReadString(slotValue, "path");
                        slot.baseTypeName = ReadString(slotValue, "baseTypeName");
                        slot.uniqueName = ReadString(slotValue, "uniqueName");
                        ReadInteger(slotValue, "itemLevel", slot.itemLevel);
                        ReadInteger(slotValue, "rarity", slot.rarity);
                        entry.selectedSlots.push_back(std::move(slot));
                    }
                }
                if (!entry.name.empty()) m_templates.push_back(std::move(entry));
            }
        } catch (...) {
            SetStatus("Файл шаблонов повреждён. Можно создать новые шаблоны.");
        }
    }

    void SaveTemplates() {
        try {
            json entries = json::array();
            for (const SelectionTemplate& entry : m_templates) {
                json slots = json::array();
                for (const Slot& slot : entry.selectedSlots) {
                    slots.push_back({
                        {"x", slot.x}, {"y", slot.y}, {"path", slot.path},
                        {"baseTypeName", slot.baseTypeName},
                        {"uniqueName", slot.uniqueName}, {"itemLevel", slot.itemLevel},
                        {"rarity", slot.rarity}
                    });
                }
                json steps = json::array();
                for (const CraftStep& step : entry.steps) steps.push_back(CraftStepToJson(step));
                entries.push_back({
                    {"name", entry.name}, {"mode", entry.mode},
                    {"slotX", entry.slotX}, {"slotY", entry.slotY},
                    {"selectedSlots", std::move(slots)},
                    {"steps", std::move(steps)}
                });
            }
            const std::filesystem::path path = TemplatesPath();
            std::filesystem::create_directories(path.parent_path());
            std::ofstream output(path, std::ios::binary | std::ios::trunc);
            if (output) output << json{{"templates", std::move(entries)}}.dump(2);
        } catch (...) {
            SetStatus("Не удалось сохранить шаблоны.");
        }
    }

    void LoadModWeights() {
        try {
            std::ifstream input(ModWeightsPath(), std::ios::binary);
            if (!input) return;
            const json root = json::parse(input);
            const std::string selectedType = ReadString(root, "selectedType");
            CopyToBuffer(m_weightTypeBuffer, selectedType);
            ReadInteger(root, "itemLevel", m_weightItemLevel);
            m_weightItemLevel = std::clamp(m_weightItemLevel, 0, 100);
            if (!root.contains("types") || !root["types"].is_object()) return;
            for (auto it = root["types"].begin(); it != root["types"].end(); ++it) {
                if (!it.value().is_array()) continue;
                auto& rows = m_modWeights[it.key()];
                for (const json& value : it.value()) {
                    ModWeight row;
                    row.name = ReadString(value, "name");
                    row.id = ReadString(value, "id");
                    ReadInteger(value, "weight", row.weight);
                    ReadInteger(value, "minimumItemLevel", row.minimumItemLevel);
                    row.weight = std::max(row.weight, 0);
                    row.minimumItemLevel = std::clamp(row.minimumItemLevel, 1, 100);
                    rows.push_back(std::move(row));
                }
            }
        } catch (...) {
            SetStatus("Файл весов модов повреждён. Его можно пересоздать через вкладку весов.");
        }
    }

    void SaveModWeights() {
        try {
            json types = json::object();
            for (const auto& [typeName, rows] : m_modWeights) {
                json values = json::array();
                for (const ModWeight& row : rows) {
                    values.push_back({
                        {"name", row.name}, {"id", row.id}, {"weight", row.weight},
                        {"minimumItemLevel", row.minimumItemLevel}
                    });
                }
                types[typeName] = std::move(values);
            }
            const std::filesystem::path path = ModWeightsPath();
            std::filesystem::create_directories(path.parent_path());
            std::ofstream output(path, std::ios::binary | std::ios::trunc);
            if (output) {
                output << json{
                    {"selectedType", std::string(m_weightTypeBuffer.data())},
                    {"itemLevel", m_weightItemLevel},
                    {"types", std::move(types)}
                }.dump(2);
            }
        } catch (...) {
            SetStatus("Не удалось сохранить веса модов.");
        }
    }

    template <size_t Size>
    void CopyToBuffer(std::array<char, Size>& buffer, const std::string& value) {
        const size_t copyLength = std::min(value.size(), Size - 1);
        std::copy_n(value.data(), copyLength, buffer.data());
        buffer[copyLength] = '\0';
    }

    void DrawHelpTab() {
        ImGui::Columns(2, "##AutoCrafterHelpColumns", false);
        ImGui::Text("Запуск крафта");
        ImGui::Separator();
        ImGui::BulletText("Включите плагин и откройте инвентарь персонажа.");
        ImGui::BulletText("Для одного предмета задайте координаты ячейки или наведите на предмет и нажмите %s.",
                          HotkeyName(m_openHotkeyKey, m_openHotkeyModifiers).c_str());
        ImGui::BulletText("Для группы выберите режим области и выделите предметы рамкой в игре.");
        ImGui::BulletText("Проверьте цепочку и запустите её. Остановка доступна по %s.",
                          HotkeyName(m_stopHotkeyKey.load(), m_stopHotkeyModifiers.load()).c_str());
        ImGui::TextWrapped("Вкладки цепочки и условия берутся из Configs/auto_craft/config.json.");
        ImGui::NextColumn();
        ImGui::Text("Условия крафта");
        ImGui::Separator();
        ImGui::TextWrapped("Каждый целевой модификатор в текущем шаге обязателен. Сопоставляются stat key или mod id, а также минимальные значения v0 и v1.");
        ImGui::Spacing();
        ImGui::Text("Во время крафта");
        ImGui::Separator();
        ImGui::BulletText("Оставьте инвентарь открытым и не перемещайте окно игры.");
        ImGui::BulletText("Валюта должна лежать в указанном в конфигурации инвентаре.");
        ImGui::BulletText("Если крафт прерван после выбора валюты, верните её на место вручную.");
        ImGui::Columns(1);
    }

    void DrawSettingsTab() {
        ImGui::Text("Выбор предметов");
        ImGui::Separator();
        const int previousMode = m_mode;
        ImGui::RadioButton("Один предмет по позиции", &m_mode, 0);
        ImGui::SameLine();
        ImGui::RadioButton("Группа по области", &m_mode, 1);
        bool settingsChanged = previousMode != m_mode;

        if (m_mode == 0) {
            ImGui::SetNextItemWidth(100.0f);
            settingsChanged |= ImGui::InputInt("X ячейки", &m_slotX);
            ImGui::SetNextItemWidth(100.0f);
            settingsChanged |= ImGui::InputInt("Y ячейки", &m_slotY);
            m_slotX = std::max(0, m_slotX);
            m_slotY = std::max(0, m_slotY);
        } else {
            ImGui::Text("Выбрано предметов: %d", static_cast<int>(m_selectedSlots.size()));
            if (!m_running.load() && ImGui::Button(m_selectingArea
                    ? "Выбор области включён" : "Выбрать область в игре")) {
                m_selectingArea = true;
                m_draggingArea = false;
                ctx()->Overlay.SetWantsOverlayInput(true);
                SetStatus("Вернитесь в игру и выделите предметы прямоугольником.");
            }
            ImGui::SameLine();
            if (ImGui::Button("Очистить группу")) {
                m_selectedSlots.clear();
                SaveSettings();
            }
        }

        ImGui::Spacing();
        ImGui::Text("Горячие клавиши");
        ImGui::Separator();
        DrawHotkeyField("Открыть окно крафта", m_openHotkeyKey,
                         m_openHotkeyModifiers, kKeyCaptureOpen);
        int stopHotkeyKey = m_stopHotkeyKey.load();
        int stopHotkeyModifiers = m_stopHotkeyModifiers.load();
        DrawHotkeyField("Остановить крафт", stopHotkeyKey,
                         stopHotkeyModifiers, kKeyCaptureStop);
        DrawSimpleHotkeyField("Выделить область", m_selectAreaHotkeyKey, kKeyCaptureSelectArea);
        DrawSimpleHotkeyField("Отменить область", m_cancelAreaHotkeyKey, kKeyCaptureCancelArea);
        DrawSimpleHotkeyField("Добавить предмет в цепочку", m_addItemHotkeyKey, kKeyCaptureAddItem);
        DrawSimpleHotkeyField("Удалить предмет из цепочки", m_removeItemHotkeyKey, kKeyCaptureRemoveItem);
        DrawSimpleHotkeyField("Запустить крафт", m_startHotkeyKey, kKeyCaptureStart);
        if (m_keyCaptureTarget != kKeyCaptureNone) {
            ImGui::TextWrapped("Нажмите нужную комбинацию и отпустите клавиши, чтобы сохранить её.");
        }

        ImGui::Spacing();
        if (!m_running.load()) {
            if (ImGui::Button("Запустить цепочку")) StartFromCurrentMode();
        } else if (ImGui::Button("Остановить сейчас")) {
            m_cancelRequested.store(true);
            SetStatus("Остановка запрошена. Текущая операция будет прервана.");
        }
        const std::string status = GetStatus();
        ImGui::TextWrapped("%s", status.c_str());
        DrawChainSummary();
        if (settingsChanged) SaveSettings();
    }

    void DrawHotkeyField(const char* label, int& virtualKey, int& modifiers,
                         int captureTarget) {
        ImGui::PushID(captureTarget);
        ImGui::TextUnformatted(label);
        ImGui::SameLine(230.0f);
        const std::string buttonLabel =
            "Назначить: " + HotkeyName(virtualKey, modifiers);
        ImGui::BeginDisabled(m_running.load());
        if (ImGui::Button(buttonLabel.c_str())) {
            m_keyCaptureTarget = captureTarget;
            m_keyCaptureStarted = false;
            m_capturedHotkeyKey = 0;
            m_capturedHotkeyModifiers = 0;
            m_captureLastInput = std::chrono::steady_clock::now();
        }
        ImGui::EndDisabled();
        ImGui::PopID();
    }

    void DrawSimpleHotkeyField(const char* label, int& virtualKey, int captureTarget) {
        int noModifiers = 0;
        DrawHotkeyField(label, virtualKey, noModifiers, captureTarget);
    }

    void UpdateHotkeyCapture() {
        if (m_keyCaptureTarget == kKeyCaptureNone) return;
        const auto now = std::chrono::steady_clock::now();
        const int currentModifiers = CurrentModifierMask();
        const int currentKey = FindPressedNonModifierKey();
        if (currentModifiers != 0 || currentKey != 0) {
            m_keyCaptureStarted = true;
            m_capturedHotkeyModifiers |= currentModifiers;
            if (m_capturedHotkeyKey == 0 && currentKey != 0) {
                m_capturedHotkeyKey = currentKey;
            }
            m_captureLastInput = now;
            return;
        }
        if (!m_keyCaptureStarted || now - m_captureLastInput < 300ms) return;

        if (m_capturedHotkeyKey != 0 || m_capturedHotkeyModifiers != 0) {
            if (m_keyCaptureTarget == kKeyCaptureOpen) {
                m_openHotkeyKey = m_capturedHotkeyKey;
                m_openHotkeyModifiers = m_capturedHotkeyModifiers;
            } else {
                AssignCapturedHotkey(m_capturedHotkeyKey, m_capturedHotkeyModifiers);
            }
            m_openHotkeyWasDown = false;
            m_stopHotkeyWasDown = false;
            SaveSettings();
            SetStatus("Горячая клавиша сохранена.");
        }
        m_keyCaptureTarget = kKeyCaptureNone;
        m_keyCaptureStarted = false;
    }

    void AssignCapturedHotkey(int key, int modifiers) {
        switch (m_keyCaptureTarget) {
        case kKeyCaptureStop:
            m_stopHotkeyKey.store(key);
            m_stopHotkeyModifiers.store(modifiers);
            m_hasStopHotkeySetting = true;
            break;
        case kKeyCaptureSelectArea: m_selectAreaHotkeyKey = key; break;
        case kKeyCaptureCancelArea: m_cancelAreaHotkeyKey = key; break;
        case kKeyCaptureAddItem: m_addItemHotkeyKey = key; break;
        case kKeyCaptureRemoveItem: m_removeItemHotkeyKey = key; break;
        case kKeyCaptureStart: m_startHotkeyKey = key; break;
        default: break;
        }
    }

    void DrawTemplatesTab() {
        ImGui::TextWrapped("Шаблон сохраняет способ выбора и выбранную позицию или группу предметов.");
        ImGui::SetNextItemWidth(260.0f);
        ImGui::InputText("Название", m_templateNameBuffer.data(), m_templateNameBuffer.size());
        ImGui::SameLine();
        if (ImGui::Button("Сохранить текущий выбор")) {
            SelectionTemplate entry;
            entry.name = m_templateNameBuffer.data();
            if (entry.name.empty()) entry.name = "Шаблон " + std::to_string(m_templates.size() + 1);
            entry.mode = m_mode;
            entry.slotX = m_slotX;
            entry.slotY = m_slotY;
            entry.selectedSlots = m_selectedSlots;
            entry.steps = m_editableChain.steps;
            const auto existing = std::find_if(m_templates.begin(), m_templates.end(),
                [&entry](const SelectionTemplate& value) { return value.name == entry.name; });
            if (existing == m_templates.end()) m_templates.push_back(std::move(entry));
            else *existing = std::move(entry);
            SaveTemplates();
        }

        ImGui::Separator();
        if (m_templates.empty()) {
            ImGui::TextDisabled("Сохранённых шаблонов пока нет.");
            return;
        }
        ImGui::BeginChild("##AutoCrafterTemplateList", ImVec2(0.0f, 180.0f), true);
        for (size_t index = 0; index < m_templates.size(); ++index) {
            ImGui::PushID(static_cast<int>(index));
            if (ImGui::Selectable(m_templates[index].name.c_str(),
                                  m_selectedTemplate == static_cast<int>(index))) {
                m_selectedTemplate = static_cast<int>(index);
            }
            ImGui::PopID();
        }
        ImGui::EndChild();
        ImGui::BeginDisabled(m_selectedTemplate < 0 ||
                             m_selectedTemplate >= static_cast<int>(m_templates.size()));
        if (ImGui::Button("Применить шаблон")) {
            const SelectionTemplate& entry = m_templates[static_cast<size_t>(m_selectedTemplate)];
            m_mode = entry.mode;
            m_slotX = entry.slotX;
            m_slotY = entry.slotY;
            m_selectedSlots = entry.selectedSlots;
            m_editableChain.steps = entry.steps;
            m_selectedStep = entry.steps.empty() ? -1 : 0;
            SaveCurrentCraftChain();
            SaveSettings();
            SetStatus("Шаблон применён.");
        }
        ImGui::SameLine();
        if (ImGui::Button("Удалить шаблон")) {
            m_templates.erase(m_templates.begin() + m_selectedTemplate);
            m_selectedTemplate = -1;
            SaveTemplates();
        }
        ImGui::EndDisabled();
    }

    void DrawHistoryTab() {
        std::lock_guard<std::mutex> lock(m_historyMutex);
        if (m_history.empty()) {
            ImGui::TextWrapped("Крафтов пока не было. Запуски и их результат появятся здесь.");
            return;
        }
        ImGui::BeginChild("##AutoCrafterHistory", ImVec2(0.0f, 0.0f), true);
        for (auto it = m_history.rbegin(); it != m_history.rend(); ++it) {
            ImGui::BulletText("%s", it->c_str());
        }
        ImGui::EndChild();
    }

    void DrawModWeightsTab() {
        ImGui::TextWrapped("Задайте веса по базовому типу предмета. Для конкретного предмета укажите его уровень, чтобы исключить моды с более высоким минимальным уровнем.");
        ImGui::SetNextItemWidth(300.0f);
        if (ImGui::InputText("Тип предмета", m_weightTypeBuffer.data(), m_weightTypeBuffer.size())) {
            SaveModWeights();
        }
        ImGui::SameLine();
        if (ImGui::Button("Взять тип выбранного предмета")) {
            const PluginSDK::InventoryItem* item = CurrentSelectedItem();
            if (item && !item->BaseTypeName.empty()) {
                CopyToBuffer(m_weightTypeBuffer, item->BaseTypeName);
                m_weightItemLevel = std::clamp(item->ItemLevel, 0, 100);
                SaveModWeights();
            } else {
                SetStatus("Не удалось определить тип. Откройте инвентарь или выберите предмет.");
            }
        }
        ImGui::SetNextItemWidth(120.0f);
        if (ImGui::InputInt("Уровень предмета", &m_weightItemLevel, 1, 5)) {
            m_weightItemLevel = std::clamp(m_weightItemLevel, 0, 100);
            SaveModWeights();
        }
        ImGui::SameLine();
        ImGui::TextDisabled("0 отключает фильтр по уровню");

        const std::string typeName = m_weightTypeBuffer.data();
        if (typeName.empty()) {
            ImGui::TextDisabled("Введите тип предмета или возьмите его из текущего выбора.");
            return;
        }
        std::vector<ModWeight>& rows = m_modWeights[typeName];
        if (ImGui::Button("Добавить модификатор")) {
            rows.push_back({"Новый мод", "", 0, 1});
            SaveModWeights();
        }

        const auto eligibleWeightTotal = [&]() {
            long long total = 0;
            for (const ModWeight& row : rows) {
                const bool levelEligible = m_weightItemLevel == 0 ||
                    row.minimumItemLevel <= m_weightItemLevel;
                if (levelEligible) total += std::max(row.weight, 0);
            }
            return total;
        };
        long long totalWeight = eligibleWeightTotal();
        ImGui::SameLine();
        ImGui::Text("Сумма подходящих весов: %lld", totalWeight);
        if (!ImGui::BeginTable("##AutoCrafterModWeights", 6,
                ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg |
                ImGuiTableFlags_SizingStretchProp)) {
            return;
        }
        ImGui::TableSetupColumn("Модификатор");
        ImGui::TableSetupColumn("ID мода");
        ImGui::TableSetupColumn("Мин. ilvl", ImGuiTableColumnFlags_WidthFixed, 90.0f);
        ImGui::TableSetupColumn("Вес", ImGuiTableColumnFlags_WidthFixed, 100.0f);
        ImGui::TableSetupColumn("Доля", ImGuiTableColumnFlags_WidthFixed, 100.0f);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 36.0f);
        ImGui::TableHeadersRow();
        int removeIndex = -1;
        for (size_t index = 0; index < rows.size(); ++index) {
            ModWeight& row = rows[index];
            ImGui::PushID(static_cast<int>(index));
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            std::array<char, 160> nameBuffer{};
            CopyToBuffer(nameBuffer, row.name);
            if (ImGui::InputText("##ModName", nameBuffer.data(), nameBuffer.size())) {
                row.name = nameBuffer.data();
                SaveModWeights();
            }
            ImGui::TableSetColumnIndex(1);
            std::array<char, 160> idBuffer{};
            CopyToBuffer(idBuffer, row.id);
            if (ImGui::InputText("##ModId", idBuffer.data(), idBuffer.size())) {
                row.id = idBuffer.data();
                SaveModWeights();
            }
            ImGui::TableSetColumnIndex(2);
            if (ImGui::InputInt("##MinimumItemLevel", &row.minimumItemLevel, 1, 5)) {
                row.minimumItemLevel = std::clamp(row.minimumItemLevel, 1, 100);
                SaveModWeights();
                totalWeight = eligibleWeightTotal();
            }
            ImGui::TableSetColumnIndex(3);
            if (ImGui::InputInt("##ModWeight", &row.weight, 1, 100)) {
                row.weight = std::max(row.weight, 0);
                SaveModWeights();
                totalWeight = eligibleWeightTotal();
            }
            ImGui::TableSetColumnIndex(4);
            const bool levelEligible = m_weightItemLevel == 0 ||
                row.minimumItemLevel <= m_weightItemLevel;
            const double chance = totalWeight > 0 && levelEligible
                ? static_cast<double>(row.weight) * 100.0 / totalWeight : 0.0;
            if (!levelEligible) ImGui::TextDisabled("ilvl недоступен");
            else if (totalWeight > 0) ImGui::Text("%.2f%%", chance);
            else ImGui::TextDisabled("—");
            ImGui::TableSetColumnIndex(5);
            if (ImGui::SmallButton("×")) removeIndex = static_cast<int>(index);
            ImGui::PopID();
        }
        ImGui::EndTable();
        if (removeIndex >= 0 && removeIndex < static_cast<int>(rows.size())) {
            rows.erase(rows.begin() + removeIndex);
            SaveModWeights();
        }
        ImGui::Spacing();
        ImGui::TextDisabled("Доли рассчитаны среди внесённых строк. Для фактического игрового шанса нужны все моды, доступные для этого типа и уровня предмета.");
    }

    const PluginSDK::InventoryItem* CurrentSelectedItem() const {
        const PluginSDK::InventoryItem* item = nullptr;
        if (m_mode == 0) {
            item = FindItemAt(m_selectionGrid, m_slotX, m_slotY);
        } else if (!m_selectedSlots.empty()) {
            item = FindTarget(m_selectionGrid, m_selectedSlots.front());
        }
        return item;
    }

    void DrawCraftWindow() {
        bool keepOpen = m_craftWindowOpen;
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f),
                                ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(780.0f, 620.0f), ImGuiCond_Appearing);
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoSavedSettings;
        if (ImGui::Begin("AutoCrafter-Chain", &keepOpen, flags)) {
            if (m_craftWindowTargetValid) {
                const char* itemName = m_craftWindowTarget.uniqueName.empty()
                    ? m_craftWindowTarget.baseTypeName.c_str()
                    : m_craftWindowTarget.uniqueName.c_str();
                const ImVec4 rarityColor = m_craftWindowTarget.rarity >= 2
                    ? ImVec4(1.0f, 0.78f, 0.25f, 1.0f)
                    : (m_craftWindowTarget.rarity == 1
                        ? ImVec4(0.45f, 0.68f, 1.0f, 1.0f)
                        : ImVec4(0.92f, 0.94f, 0.98f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_Text, rarityColor);
                ImGui::TextUnformatted(itemName);
                ImGui::PopStyleColor();
                const std::string itemTag = ItemTagFromPath(m_craftWindowTarget.path);
                if (!itemTag.empty()) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("[%s]", itemTag.c_str());
                }
                ImGui::SameLine();
                ImGui::TextDisabled("X %d, Y %d", m_craftWindowTarget.x, m_craftWindowTarget.y);
            }
            DrawCraftTemplateBar();
            ImGui::Spacing();
            DrawCraftChainEditor();
            ImGui::Spacing();
            if (!m_running.load()) {
                ImGui::BeginDisabled(!m_craftWindowTargetValid);
                if (ImGui::Button("Запустить крафт", ImVec2(180.0f, 0.0f))) {
                    StartWithTargets({m_craftWindowTarget});
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (ImGui::Button("Закрыть")) keepOpen = false;
            } else {
                ImGui::TextWrapped("Крафт выполняется. Нажмите %s для остановки.",
                    HotkeyName(m_stopHotkeyKey.load(), m_stopHotkeyModifiers.load()).c_str());
                if (ImGui::Button("Остановить сейчас", ImVec2(180.0f, 0.0f))) {
                    m_cancelRequested.store(true);
                    SetStatus("Остановка запрошена.");
                }
            }
            const std::string status = GetStatus();
            ImGui::TextWrapped("%s", status.c_str());
        }
        ImGui::End();
        m_craftWindowOpen = keepOpen;
        if (!m_craftWindowOpen) {
            m_craftWindowTargetValid = false;
            ctx()->Overlay.SetWantsOverlayInput(false);
        }
    }

    void DrawCraftTemplateBar() {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.12f, 0.30f, 0.20f, 0.9f));
        ImGui::BeginChild("##CraftTemplates", ImVec2(0.0f, 70.0f), true);
        ImGui::TextUnformatted("Шаблон");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(250.0f);
        const char* currentName = m_selectedCraftTemplate >= 0 &&
            m_selectedCraftTemplate < static_cast<int>(m_templates.size())
                ? m_templates[static_cast<size_t>(m_selectedCraftTemplate)].name.c_str()
                : "Выберите шаблон";
        if (ImGui::BeginCombo("##CraftTemplateChoice", currentName)) {
            for (size_t index = 0; index < m_templates.size(); ++index) {
                const bool selected = m_selectedCraftTemplate == static_cast<int>(index);
                if (ImGui::Selectable(m_templates[index].name.c_str(), selected)) {
                    m_selectedCraftTemplate = static_cast<int>(index);
                    m_editableChain.steps = m_templates[index].steps;
                    m_selectedStep = m_editableChain.steps.empty() ? -1 : 0;
                    SaveCurrentCraftChain();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::SetNextItemWidth(180.0f);
        ImGui::InputText("##CraftTemplateName", m_templateNameBuffer.data(),
                         m_templateNameBuffer.size());
        ImGui::SameLine();
        if (ImGui::Button("+")) SaveCraftTemplate();
        ImGui::SameLine();
        ImGui::BeginDisabled(m_selectedCraftTemplate < 0 ||
                             m_selectedCraftTemplate >= static_cast<int>(m_templates.size()));
        if (ImGui::Button("Удалить")) {
            m_templates.erase(m_templates.begin() + m_selectedCraftTemplate);
            m_selectedCraftTemplate = -1;
            SaveTemplates();
        }
        ImGui::EndDisabled();
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    void SaveCraftTemplate() {
        SelectionTemplate entry;
        entry.name = m_templateNameBuffer.data();
        if (entry.name.empty()) entry.name = "Шаблон " + std::to_string(m_templates.size() + 1);
        entry.mode = m_mode;
        entry.slotX = m_slotX;
        entry.slotY = m_slotY;
        entry.selectedSlots = m_selectedSlots;
        entry.steps = m_editableChain.steps;
        const auto existing = std::find_if(m_templates.begin(), m_templates.end(),
            [&entry](const SelectionTemplate& value) { return value.name == entry.name; });
        if (existing == m_templates.end()) {
            m_templates.push_back(std::move(entry));
            m_selectedCraftTemplate = static_cast<int>(m_templates.size() - 1);
        } else {
            *existing = std::move(entry);
            m_selectedCraftTemplate = static_cast<int>(std::distance(m_templates.begin(), existing));
        }
        SaveTemplates();
    }

    bool InputString(const char* label, std::string& value, size_t capacity = 512) {
        std::vector<char> buffer(capacity, '\0');
        const size_t length = std::min(value.size(), capacity - 1);
        std::copy_n(value.data(), length, buffer.data());
        if (!ImGui::InputText(label, buffer.data(), buffer.size())) return false;
        value.assign(buffer.data());
        return true;
    }

    void DrawCraftChainEditor() {
        ImGui::RadioButton("Шаги", &m_editorMode, 0);
        ImGui::SameLine();
        ImGui::RadioButton("Граф", &m_editorMode, 1);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.32f, 0.12f, 0.14f, 0.85f));
        ImGui::BeginChild("##CraftChainEditor", ImVec2(0.0f, 360.0f), true);
        if (m_editorMode == 1) {
            DrawCraftGraph();
        } else {
            DrawCraftSteps();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }

    void DrawCraftSteps() {
        ImGui::BeginChild("##CraftStepList", ImVec2(205.0f, 0.0f), true);
        for (size_t index = 0; index < m_editableChain.steps.size(); ++index) {
            const std::string label = std::to_string(index + 1) + ". " +
                m_editableChain.steps[index].name;
            if (ImGui::Selectable(label.c_str(), m_selectedStep == static_cast<int>(index))) {
                m_selectedStep = static_cast<int>(index);
            }
        }
        if (ImGui::Button("+ Добавить шаг")) {
            CraftStep step;
            step.name = "Шаг " + std::to_string(m_editableChain.steps.size() + 1);
            step.maximumAttempts = 50;
            if (!m_editableChain.steps.empty()) {
                m_editableChain.steps.back().successAction = kStepActionNext;
            }
            m_editableChain.steps.push_back(std::move(step));
            m_selectedStep = static_cast<int>(m_editableChain.steps.size() - 1);
            SaveCurrentCraftChain();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(m_selectedStep < 0 ||
            m_selectedStep >= static_cast<int>(m_editableChain.steps.size()));
        if (ImGui::Button("Удалить")) {
            const int deletedStep = m_selectedStep;
            m_editableChain.steps.erase(m_editableChain.steps.begin() + deletedStep);
            m_selectedStep = m_editableChain.steps.empty() ? -1 :
                std::min(m_selectedStep, static_cast<int>(m_editableChain.steps.size() - 1));
            for (CraftStep& step : m_editableChain.steps) {
                if (step.successTargetIndex == deletedStep) step.successTargetIndex = -1;
                else if (step.successTargetIndex > deletedStep) --step.successTargetIndex;
                if (step.failureTargetIndex == deletedStep) step.failureTargetIndex = -1;
                else if (step.failureTargetIndex > deletedStep) --step.failureTargetIndex;
            }
            SaveCurrentCraftChain();
        }
        ImGui::EndDisabled();
        ImGui::EndChild();
        ImGui::SameLine();
        ImGui::BeginChild("##CraftStepFields", ImVec2(0.0f, 0.0f), false);
        if (m_selectedStep >= 0 && m_selectedStep < static_cast<int>(m_editableChain.steps.size())) {
            CraftStep& step = m_editableChain.steps[static_cast<size_t>(m_selectedStep)];
            bool changed = false;
            changed |= InputString("Название шага", step.name);
            changed |= ImGui::Checkbox("Применить валюту один раз", &step.applyOnce);
            const char* selectedCurrency = !step.currencyName.empty()
                ? step.currencyName.c_str()
                : (step.currencyPath.empty() ? "Выберите валюту из инвентаря"
                                             : step.currencyPath.c_str());
            if (ImGui::BeginCombo("Валюта", selectedCurrency)) {
                for (const PluginSDK::InventoryItem& item : m_selectionGrid.Items) {
                    if (!IsCurrencyItem(item)) continue;
                    const std::string label = item.BaseTypeName.empty()
                        ? item.Path : item.BaseTypeName;
                    const bool selected = step.currencyPath == item.Path;
                    if (ImGui::Selectable(label.c_str(), selected)) {
                        step.currencyName = label;
                        step.currencyPath = item.Path;
                        changed = true;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::SetNextItemWidth(310.0f);
            changed |= InputString("Название валюты", step.currencyName);
            ImGui::SetNextItemWidth(310.0f);
            changed |= InputString("Путь валюты", step.currencyPath);
            if (!step.applyOnce) {
                ImGui::SetNextItemWidth(120.0f);
                changed |= ImGui::InputInt("Лимит попыток", &step.maximumAttempts);
                step.maximumAttempts = std::clamp(step.maximumAttempts, 1, kMaximumStageAttempts);
                ImGui::Separator();
                ImGui::TextUnformatted("Условия модификаторов");
                for (size_t index = 0; index < step.goals.size(); ++index) {
                    Goal& goal = step.goals[index];
                    ImGui::PushID(static_cast<int>(index));
                    ImGui::Text("Условие %d", static_cast<int>(index + 1));
                    ImGui::SetNextItemWidth(-1.0f);
                    changed |= InputString("Описание", goal.description);
                    ImGui::SetNextItemWidth(205.0f);
                    changed |= InputString("Mod ID", goal.modId);
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(205.0f);
                    changed |= InputString("Stat key", goal.statKey);
                    ImGui::SameLine();
                    if (ImGui::SmallButton("×")) {
                        step.goals.erase(step.goals.begin() + static_cast<std::ptrdiff_t>(index));
                        changed = true;
                        ImGui::PopID();
                        break;
                    }
                    ImGui::SetNextItemWidth(150.0f);
                    changed |= ImGui::InputFloat("Минимум v0", &goal.minimumValue0);
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(150.0f);
                    changed |= ImGui::InputFloat("Минимум v1", &goal.minimumValue1);
                    ImGui::PopID();
                }
                if (ImGui::Button("+ Условие")) {
                    step.goals.emplace_back();
                    changed = true;
                }
            }
            ImGui::Separator();
            DrawStepTransition("При успехе", step.successAction, step.successTargetIndex, changed);
            DrawStepTransition("При провале", step.failureAction, step.failureTargetIndex, changed);
            if (changed && !SaveCurrentCraftChain()) SetStatus("Не удалось сохранить цепочку.");
        }
        ImGui::EndChild();
    }

    void DrawStepTransition(const char* label, int& action, int& targetIndex, bool& changed) {
        static const char* actions[] = {"Следующий шаг", "Повторить шаг", "Перейти к шагу", "Завершить", "Остановить"};
        ImGui::PushID(label);
        ImGui::TextUnformatted(label);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(150.0f);
        changed |= ImGui::Combo(label, &action, actions, IM_ARRAYSIZE(actions));
        if (action == kStepActionGoTo) {
            if (targetIndex < 0 || targetIndex >= static_cast<int>(m_editableChain.steps.size())) {
                targetIndex = 0;
                changed = true;
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(90.0f);
            int displayedTarget = targetIndex + 1;
            if (ImGui::InputInt("Номер шага", &displayedTarget)) {
                targetIndex = std::clamp(displayedTarget - 1, 0,
                    std::max(0, static_cast<int>(m_editableChain.steps.size()) - 1));
                changed = true;
            }
        }
        ImGui::PopID();
    }

    void DrawCraftGraph() {
        if (ImGui::Button("+ Добавить шаг")) {
            CraftStep step;
            step.name = "Шаг " + std::to_string(m_editableChain.steps.size() + 1);
            step.maximumAttempts = 50;
            if (!m_editableChain.steps.empty()) {
                m_editableChain.steps.back().successAction = kStepActionNext;
            }
            m_editableChain.steps.push_back(std::move(step));
            m_selectedStep = static_cast<int>(m_editableChain.steps.size() - 1);
            SaveCurrentCraftChain();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(m_selectedStep < 0 ||
            m_selectedStep >= static_cast<int>(m_editableChain.steps.size()));
        if (ImGui::Button("Параметры выбранного шага")) m_editorMode = 0;
        ImGui::EndDisabled();
        ImGui::Separator();
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        const float nodeWidth = 390.0f;
        const float nodeHeight = 58.0f;
        const float nodeSpacing = 30.0f;
        const float graphHeight = std::max(220.0f,
            static_cast<float>(m_editableChain.steps.size()) * (nodeHeight + nodeSpacing) + 20.0f);
        ImGui::InvisibleButton("##CraftGraphCanvas", ImVec2(nodeWidth + 150.0f, graphHeight));
        for (size_t index = 0; index < m_editableChain.steps.size(); ++index) {
            const CraftStep& step = m_editableChain.steps[index];
            const float y = origin.y + 12.0f + static_cast<float>(index) * (nodeHeight + nodeSpacing);
            const ImVec2 min(origin.x + 12.0f, y);
            const ImVec2 max(min.x + nodeWidth, min.y + nodeHeight);
            const bool selected = m_selectedStep == static_cast<int>(index);
            drawList->AddRectFilled(min, max, selected ? IM_COL32(80, 103, 142, 245) : IM_COL32(46, 54, 68, 235), 5.0f);
            drawList->AddRect(min, max, selected ? IM_COL32(155, 190, 255, 255) : IM_COL32(130, 139, 152, 220), 5.0f, 0, 2.0f);
            drawList->AddText(ImVec2(min.x + 12.0f, min.y + 8.0f), IM_COL32(245, 245, 245, 255), step.name.c_str());
            const std::string actionText = step.applyOnce ? "Применить один раз" :
                (step.goals.empty() ? "Условие не задано" : "Ожидание условий модов");
            drawList->AddText(ImVec2(min.x + 12.0f, min.y + 31.0f), IM_COL32(190, 196, 205, 255), actionText.c_str());
            ImGui::SetCursorScreenPos(min);
            ImGui::InvisibleButton(("##CraftGraphNode" + std::to_string(index)).c_str(), ImVec2(nodeWidth, nodeHeight));
            if (ImGui::IsItemClicked()) m_selectedStep = static_cast<int>(index);
        }
        for (size_t index = 0; index < m_editableChain.steps.size(); ++index) {
            const CraftStep& step = m_editableChain.steps[index];
            const float y = origin.y + 12.0f + static_cast<float>(index) * (nodeHeight + nodeSpacing);
            const float nodeRight = origin.x + 12.0f + nodeWidth;
            const float routeLane = nodeRight + 45.0f;
            const int successTarget = step.successAction == kStepActionNext ? static_cast<int>(index) + 1
                : (step.successAction == kStepActionRepeat ? static_cast<int>(index)
                : (step.successAction == kStepActionGoTo ? step.successTargetIndex : -1));
            const int failureTarget = step.failureAction == kStepActionNext ? static_cast<int>(index) + 1
                : (step.failureAction == kStepActionRepeat ? static_cast<int>(index)
                : (step.failureAction == kStepActionGoTo ? step.failureTargetIndex : -1));
            if (successTarget >= 0 && successTarget < static_cast<int>(m_editableChain.steps.size())) {
                const float startY = y + nodeHeight * 0.35f;
                const float targetY = origin.y + 12.0f + successTarget * (nodeHeight + nodeSpacing) + nodeHeight * 0.35f;
                const ImU32 color = IM_COL32(74, 220, 125, 255);
                drawList->AddLine(ImVec2(nodeRight, startY), ImVec2(routeLane, startY), color, 2.0f);
                drawList->AddLine(ImVec2(routeLane, startY), ImVec2(routeLane, targetY), color, 2.0f);
                drawList->AddLine(ImVec2(routeLane, targetY), ImVec2(nodeRight, targetY), color, 2.0f);
                drawList->AddTriangleFilled(ImVec2(nodeRight, targetY), ImVec2(nodeRight + 8.0f, targetY - 5.0f),
                                            ImVec2(nodeRight + 8.0f, targetY + 5.0f), color);
                drawList->AddText(ImVec2(nodeRight + 3.0f, startY - 16.0f), IM_COL32(95, 235, 140, 255), "Успех");
            } else if (step.successAction == kStepActionFinish ||
                       step.successAction == kStepActionStop ||
                       step.successAction == kStepActionNext) {
                const char* resultLabel = step.successAction == kStepActionStop
                    ? "Успех → стоп" : "Успех → конец";
                const float startY = y + nodeHeight * 0.35f;
                drawList->AddLine(ImVec2(nodeRight, startY), ImVec2(nodeRight + 18.0f, startY),
                                  IM_COL32(74, 220, 125, 255), 2.0f);
                drawList->AddText(ImVec2(nodeRight + 22.0f, startY - 8.0f),
                                  IM_COL32(95, 235, 140, 255), resultLabel);
            }
            if (failureTarget >= 0 && failureTarget < static_cast<int>(m_editableChain.steps.size())) {
                const float startY = y + nodeHeight * 0.75f;
                const float targetY = origin.y + 12.0f + failureTarget * (nodeHeight + nodeSpacing) + nodeHeight * 0.75f;
                const float failureLane = routeLane + 24.0f;
                const ImU32 color = IM_COL32(245, 75, 75, 255);
                drawList->AddLine(ImVec2(nodeRight, startY), ImVec2(failureLane, startY), color, 2.0f);
                drawList->AddLine(ImVec2(failureLane, startY), ImVec2(failureLane, targetY), color, 2.0f);
                drawList->AddLine(ImVec2(failureLane, targetY), ImVec2(nodeRight, targetY), color, 2.0f);
                drawList->AddTriangleFilled(ImVec2(nodeRight, targetY), ImVec2(nodeRight + 8.0f, targetY - 5.0f),
                                            ImVec2(nodeRight + 8.0f, targetY + 5.0f), color);
                drawList->AddText(ImVec2(nodeRight + 3.0f, startY - 16.0f), IM_COL32(255, 110, 110, 255), "Провал");
            } else if (step.failureAction == kStepActionFinish ||
                       step.failureAction == kStepActionStop ||
                       step.failureAction == kStepActionNext) {
                const char* resultLabel = step.failureAction == kStepActionStop
                    ? "Провал → стоп" : "Провал → конец";
                const float startY = y + nodeHeight * 0.75f;
                drawList->AddLine(ImVec2(nodeRight, startY), ImVec2(nodeRight + 18.0f, startY),
                                  IM_COL32(245, 75, 75, 255), 2.0f);
                drawList->AddText(ImVec2(nodeRight + 22.0f, startY - 8.0f),
                                  IM_COL32(255, 110, 110, 255), resultLabel);
            }
        }
        if (m_selectedStep >= 0 && m_selectedStep < static_cast<int>(m_editableChain.steps.size())) {
            ImGui::SetCursorScreenPos(ImVec2(origin.x + nodeWidth + 175.0f, origin.y + 4.0f));
            ImGui::TextWrapped("Выбран шаг %d. Настройте переходы через параметры шага. Красная стрелка задаёт действие при провале.", m_selectedStep + 1);
        }
    }

    const PluginSDK::InventoryItem* FindItemAtCursor() const {
        if (!m_selectionGrid.Grid.Valid) return nullptr;
        const ImVec2 cursor = ImGui::GetIO().MousePos;
        for (const PluginSDK::InventoryItem& item : m_selectionGrid.Items) {
            if (IsCurrencyItem(item)) continue;
            float left = 0.0f;
            float top = 0.0f;
            float right = 0.0f;
            float bottom = 0.0f;
            if (item.ScreenValid && item.ScreenW > 0.0f && item.ScreenH > 0.0f) {
                left = item.ScreenX;
                top = item.ScreenY;
                right = left + item.ScreenW;
                bottom = top + item.ScreenH;
            } else if (m_selectionGrid.Grid.Valid && m_selectionGrid.Grid.CellSize > 0.0f) {
                const float cell = m_selectionGrid.Grid.CellSize;
                left = m_selectionGrid.Grid.GridScreenX + item.SlotX * cell;
                top = m_selectionGrid.Grid.GridScreenY + item.SlotY * cell;
                right = left + std::max(item.Width, 1) * cell;
                bottom = top + std::max(item.Height, 1) * cell;
            } else {
                continue;
            }
            if (cursor.x >= left && cursor.x < right &&
                cursor.y >= top && cursor.y < bottom) {
                return &item;
            }
        }
        return nullptr;
    }

    void AddHoveredItemToSelection() {
        const PluginSDK::InventoryItem* item = FindItemAtCursor();
        if (!item) {
            SetStatus("Наведите курсор на предмет в инвентаре.");
            return;
        }
        const Slot slot = MakeSlot(*item);
        const auto duplicate = std::find_if(m_selectedSlots.begin(), m_selectedSlots.end(),
            [&slot](const Slot& selected) {
                return selected.x == slot.x && selected.y == slot.y &&
                    selected.path == slot.path && selected.itemLevel == slot.itemLevel;
            });
        if (duplicate != m_selectedSlots.end()) {
            SetStatus("Предмет уже добавлен в группу.");
            return;
        }
        if (m_selectedSlots.size() >= kMaximumTargets) {
            SetStatus("Достигнут лимит в 60 предметов.");
            return;
        }
        m_mode = 1;
        m_selectedSlots.push_back(slot);
        SaveSettings();
        SetStatus("Предмет добавлен в группу.");
    }

    void RemoveHoveredItemFromSelection() {
        const PluginSDK::InventoryItem* item = FindItemAtCursor();
        if (!item) {
            SetStatus("Наведите курсор на предмет из группы.");
            return;
        }
        const auto selected = std::find_if(m_selectedSlots.begin(), m_selectedSlots.end(),
            [item](const Slot& slot) {
                return slot.x == item->SlotX && slot.y == item->SlotY &&
                    slot.path == item->Path && slot.itemLevel == item->ItemLevel;
            });
        if (selected == m_selectedSlots.end()) {
            SetStatus("Предмета нет в группе.");
            return;
        }
        m_selectedSlots.erase(selected);
        SaveSettings();
        SetStatus("Предмет удалён из группы.");
    }

    void OpenCraftWindowForHoveredItem() {
        const PluginSDK::InventoryItem* item = FindItemAtCursor();
        if (!item) {
            SetStatus("Наведите курсор на предмет в инвентаре и повторите горячую клавишу.");
            return;
        }
        m_craftWindowTarget = MakeSlot(*item);
        m_craftWindowTargetValid = true;
        m_craftWindowOpen = true;
        ctx()->Overlay.SetWantsOverlayInput(true);
    }

    bool HasSelectionToOutline() const {
        return m_running.load() || m_mode == 0 ||
            !m_selectedSlots.empty() || m_craftWindowTargetValid;
    }

    bool ItemMatchesSlot(const PluginSDK::InventoryItem& item, const Slot& slot) const {
        if (slot.path.empty()) {
            return slot.x >= item.SlotX &&
                slot.x < item.SlotX + std::max(item.Width, 1) &&
                slot.y >= item.SlotY &&
                slot.y < item.SlotY + std::max(item.Height, 1);
        }
        return item.SlotX == slot.x && item.SlotY == slot.y &&
            item.Path == slot.path && item.BaseTypeName == slot.baseTypeName &&
            item.UniqueName == slot.uniqueName && item.ItemLevel == slot.itemLevel;
    }

    void DrawSelectionOutlines(ImDrawList* drawList) const {
        if (!m_selectionGrid.Grid.Valid) return;
        const float cell = m_selectionGrid.Grid.CellSize;
        if (cell <= 0.0f) return;
        std::vector<Slot> activeTargets;
        std::vector<Slot> completedTargets;
        Slot currentTarget;
        bool hasCurrentTarget = false;
        {
            std::lock_guard<std::mutex> lock(m_targetMutex);
            activeTargets = m_activeCraftTargets;
            completedTargets = m_completedTargets;
            currentTarget = m_currentCraftTarget;
            hasCurrentTarget = m_hasCurrentCraftTarget;
        }
        for (const PluginSDK::InventoryItem& item : m_selectionGrid.Items) {
            if (IsCurrencyItem(item)) continue;
            bool selected = false;
            if (m_running.load()) {
                for (const Slot& slot : activeTargets) {
                    selected = selected || ItemMatchesSlot(item, slot);
                }
            } else if (m_mode == 0) {
                const bool coversX = m_slotX >= item.SlotX &&
                    m_slotX < item.SlotX + std::max(item.Width, 1);
                const bool coversY = m_slotY >= item.SlotY &&
                    m_slotY < item.SlotY + std::max(item.Height, 1);
                selected = coversX && coversY;
            }
            if (!m_running.load() && m_mode == 1) {
                for (const Slot& slot : m_selectedSlots) {
                    selected = selected || ItemMatchesSlot(item, slot);
                }
            }
            const bool overlayTarget = m_craftWindowTargetValid &&
                ItemMatchesSlot(item, m_craftWindowTarget);
            const bool completed = std::any_of(completedTargets.begin(), completedTargets.end(),
                [this, &item](const Slot& slot) { return ItemMatchesSlot(item, slot); });
            const bool current = hasCurrentTarget && ItemMatchesSlot(item, currentTarget);
            if (!selected && !overlayTarget && !completed && !current) continue;

            ImVec2 topLeft;
            ImVec2 bottomRight;
            if (item.ScreenValid && item.ScreenW > 0.0f && item.ScreenH > 0.0f) {
                topLeft = ImVec2(item.ScreenX, item.ScreenY);
                bottomRight = ImVec2(item.ScreenX + item.ScreenW,
                                     item.ScreenY + item.ScreenH);
            } else {
                topLeft = ImVec2(m_selectionGrid.Grid.GridScreenX + item.SlotX * cell,
                                 m_selectionGrid.Grid.GridScreenY + item.SlotY * cell);
                bottomRight = ImVec2(topLeft.x + std::max(item.Width, 1) * cell,
                                     topLeft.y + std::max(item.Height, 1) * cell);
            }
            const ImU32 color = completed ? IM_COL32(70, 225, 115, 255)
                : (current || overlayTarget ? IM_COL32(255, 206, 64, 255)
                                            : IM_COL32(65, 181, 255, 255));
            const ImU32 fill = completed ? IM_COL32(60, 210, 105, 30)
                : (current || overlayTarget ? IM_COL32(255, 195, 50, 28)
                                            : IM_COL32(50, 155, 255, 24));
            drawList->AddRectFilled(topLeft, bottomRight, fill);
            drawList->AddRect(topLeft, bottomRight, IM_COL32(10, 17, 27, 230), 0.0f, 0, 5.0f);
            drawList->AddRect(topLeft, bottomRight, color, 0.0f, 0, 2.5f);
        }
    }

    bool IsStopHotkeyDown() const {
        return IsHotkeyDown(m_stopHotkeyKey.load(), m_stopHotkeyModifiers.load());
    }

    void RecordHistory(const std::string& message) {
        const std::time_t now = std::time(nullptr);
        std::tm localTime{};
        localtime_s(&localTime, &now);
        std::ostringstream entry;
        entry << std::put_time(&localTime, "%H:%M:%S") << " — " << message;
        std::lock_guard<std::mutex> lock(m_historyMutex);
        m_history.push_back(entry.str());
        if (m_history.size() > 50) m_history.erase(m_history.begin());
    }

    void DrawChainSummary() {
        const auto now = std::chrono::steady_clock::now();
        if (now - m_lastChainPreview >= 1s) {
            m_chainPreview = LoadCurrentCraftChain();
            m_lastChainPreview = now;
        }
        const CraftConfigResult& loaded = m_chainPreview;
        if (!loaded.error.empty()) {
            ImGui::TextWrapped("%s", loaded.error.c_str());
            return;
        }
        ImGui::Spacing();
        ImGui::Text("Шагов в цепочке: %d", static_cast<int>(loaded.chain.steps.size()));
        for (size_t index = 0; index < loaded.chain.steps.size(); ++index) {
            const CraftStep& step = loaded.chain.steps[index];
            ImGui::BulletText("%zu. %s, попыток: %d, условий: %d", index + 1,
                              step.name.c_str(), step.maximumAttempts,
                              static_cast<int>(step.goals.size()));
        }
        if (loaded.chain.skippedSteps > 0) {
            ImGui::TextDisabled("Пропущено пустых или неподдерживаемых вкладок: %d",
                                loaded.chain.skippedSteps);
        }
    }

    void SetStatus(std::string status) {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_status = std::move(status);
    }

    std::string GetStatus() const {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        return m_status;
    }

    void RefreshSelectionGrid() {
        const auto now = std::chrono::steady_clock::now();
        if (now - m_lastSelectionScan < 300ms) {
            return;
        }
        m_lastSelectionScan = now;
        ctx()->Inventory.Scan(m_inventoryId);
        const uint64_t areaChangeCounter = ctx()->Game.GetAreaChangeCounter();
        const PluginSDK::InventorySnapshot snapshot = ctx()->Inventory.ReadSnapshot(m_inventoryId);
        if (!snapshot.Supported || !snapshot.Ready ||
            snapshot.AreaChangeCounter != areaChangeCounter) {
            m_selectionGrid = {};
            return;
        }
        m_selectionGrid = snapshot.Value;
    }

    void FinishAreaSelection() {
        m_draggingArea = false;
        m_selectingArea = false;
        ctx()->Overlay.SetWantsOverlayInput(false);
        m_selectedSlots.clear();
        m_mode = 1;

        const float cell = m_selectionGrid.Grid.CellSize;
        if (!m_selectionGrid.Grid.Valid || cell <= 0.0f) {
            SetStatus("Не удалось прочитать сетку инвентаря.");
            return;
        }

        const float left = std::min(m_areaStart.x, m_areaEnd.x);
        const float right = std::max(m_areaStart.x, m_areaEnd.x);
        const float top = std::min(m_areaStart.y, m_areaEnd.y);
        const float bottom = std::max(m_areaStart.y, m_areaEnd.y);
        const float gridX = m_selectionGrid.Grid.GridScreenX;
        const float gridY = m_selectionGrid.Grid.GridScreenY;
        const float gridRight = gridX + m_selectionGrid.TotalBoxesX * cell;
        const float gridBottom = gridY + m_selectionGrid.TotalBoxesY * cell;
        if (!Intersects(left, top, right, bottom, gridX, gridY, gridRight, gridBottom)) {
            SetStatus("Выделение не пересекает сетку инвентаря.");
            return;
        }

        for (const PluginSDK::InventoryItem& item : m_selectionGrid.Items) {
            if (IsCurrencyItem(item)) {
                continue;
            }
            const float itemLeft = gridX + item.SlotX * cell;
            const float itemTop = gridY + item.SlotY * cell;
            const float itemRight = itemLeft + std::max(item.Width, 1) * cell;
            const float itemBottom = itemTop + std::max(item.Height, 1) * cell;
            if (Intersects(left, top, right, bottom, itemLeft, itemTop, itemRight, itemBottom)) {
                m_selectedSlots.push_back(MakeSlot(item));
            }
        }

        if (m_selectedSlots.size() > kMaximumTargets) {
            m_selectedSlots.resize(kMaximumTargets);
        }
        SaveSettings();
        SetStatus(m_selectedSlots.empty()
            ? "В выделенной области нет предметов для крафта."
            : "Выделено предметов: " + std::to_string(m_selectedSlots.size()));
    }

    void StartFromCurrentMode() {
        if (m_running.load()) {
            return;
        }
        std::vector<Slot> targets;
        if (m_mode == 0) {
            targets.push_back({ m_slotX, m_slotY });
        } else {
            targets = m_selectedSlots;
            if (targets.empty()) {
                SetStatus("Сначала выделите область группы в игре.");
                return;
            }
        }
        StartWithTargets(std::move(targets));
    }

    void StartWithTargets(std::vector<Slot> targets) {
        if (m_running.load()) return;
        if (m_worker.joinable()) m_worker.join();
        CraftConfigResult loaded = LoadCurrentCraftChain();
        if (!loaded.error.empty()) {
            SetStatus(loaded.error);
            RecordHistory(loaded.error);
            return;
        }
        if (loaded.chain.skippedSteps > 0) {
            const std::string message = "В цепочке есть пустые или неподдерживаемые шаги. Исправьте их в редакторе.";
            SetStatus(message);
            RecordHistory(message);
            return;
        }
        m_inventoryId = loaded.chain.inventoryId;
        m_selectingArea = false;
        m_draggingArea = false;
        m_craftWindowOpen = false;
        m_craftWindowTargetValid = false;
        ctx()->Overlay.SetWantsOverlayInput(false);

        m_cancelRequested.store(false);
        {
            std::lock_guard<std::mutex> lock(m_targetMutex);
            m_activeCraftTargets = targets;
            m_completedTargets.clear();
            m_hasCurrentCraftTarget = false;
        }
        m_running.store(true);
        RecordHistory("Запущен крафт для " + std::to_string(targets.size()) + " предметов.");
        m_worker = std::thread([this, targets = std::move(targets),
                                chain = std::move(loaded.chain)]() mutable {
            RunCraftChain(std::move(targets), std::move(chain));
        });
        SetStatus("Цепочка запущена. Переключитесь на игру, если она сейчас не на переднем плане.");
    }

    bool IsGameActive() const {
        if (ctx()->Game.GetState() != PluginSDK::GameState::InGame) {
            return false;
        }
        const PluginSDK::Snapshot frame =
            ctx()->Game.GetSnapshot(PluginSDK::EntityType::Player);
        return !frame.IsPaused;
    }

    bool IsStoppedOrUnsafe(HWND gameWindow, std::string& reason) const {
        if (m_cancelRequested.load()) {
            reason = "Остановлено пользователем.";
            return true;
        }
        if (IsStopHotkeyDown()) {
            reason = "Остановлено горячей клавишей.";
            return true;
        }
        if (ctx()->Game.IsHostAutomationActive()) {
            reason = "Остановлено: POEFixer уже управляет вводом.";
            return true;
        }
        if (GetForegroundWindow() != gameWindow) {
            reason = "Остановлено: окно игры потеряло фокус.";
            return true;
        }
        if (!IsGameActive()) {
            reason = "Остановлено: игра не в активном игровом состоянии или поставлена на паузу.";
            return true;
        }
        return false;
    }

    bool WaitForGameForeground(HWND gameWindow, std::string& reason) const {
        const auto deadline = std::chrono::steady_clock::now() + 20s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (m_cancelRequested.load() || IsStopHotkeyDown()) {
                reason = m_cancelRequested.load()
                    ? "Остановлено пользователем." : "Остановлено горячей клавишей.";
                return false;
            }
            if (!ctx()->Game.IsHostAutomationActive() &&
                GetForegroundWindow() == gameWindow) {
                if (IsGameActive()) {
                    return true;
                }
            }
            std::this_thread::sleep_for(100ms);
        }
        reason = "Игра не получила фокус за 20 секунд.";
        return false;
    }

    bool WaitForInventory(PluginSDK::InventorySnapshot& inventory, int inventoryId,
                          uint64_t previousStamp,
                          int timeoutMs, bool requireNewStamp, HWND gameWindow,
                          std::string& reason) const {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            if (IsStoppedOrUnsafe(gameWindow, reason)) {
                return false;
            }
            ctx()->Inventory.Scan(inventoryId);
            const uint64_t areaChangeCounter = ctx()->Game.GetAreaChangeCounter();
            inventory = ctx()->Inventory.ReadSnapshot(inventoryId);
            if (!inventory.Supported) {
                reason = "Хост не поддерживает согласованные снимки инвентаря.";
                return false;
            }
            if (inventory.Ready && inventory.Value.Grid.Valid &&
                inventory.AreaChangeCounter == areaChangeCounter &&
                (!requireNewStamp || inventory.ScanStamp != previousStamp)) {
                return true;
            }
            std::this_thread::sleep_for(100ms);
        }
        reason = "Инвентарь не обновился. Проверьте открытый инвентарь и повторите.";
        return false;
    }

    bool WaitForDelay(HWND gameWindow, std::chrono::milliseconds duration,
                      std::string& reason) const {
        const auto deadline = std::chrono::steady_clock::now() + duration;
        while (std::chrono::steady_clock::now() < deadline) {
            if (IsStoppedOrUnsafe(gameWindow, reason)) return false;
            std::this_thread::sleep_for(10ms);
        }
        return !IsStoppedOrUnsafe(gameWindow, reason);
    }

    const PluginSDK::InventoryItem* FindTarget(const PluginSDK::Inventory& inventory,
                                                const Slot& slot) const {
        const PluginSDK::InventoryItem* item = FindItemAt(inventory, slot.x, slot.y);
        if (!item || item->Path != slot.path || item->BaseTypeName != slot.baseTypeName ||
            item->UniqueName != slot.uniqueName || item->ItemLevel != slot.itemLevel) {
            return nullptr;
        }
        return item;
    }

    const PluginSDK::InventoryItem* FindCurrency(const PluginSDK::Inventory& inventory,
                                                  const std::string& path) const {
        for (const PluginSDK::InventoryItem& item : inventory.Items) {
            if (item.Path == path && item.StackCount > 0) {
                return &item;
            }
        }
        return nullptr;
    }

    int CountCurrency(const PluginSDK::Inventory& inventory, const std::string& path) const {
        int count = 0;
        for (const PluginSDK::InventoryItem& item : inventory.Items) {
            if (item.Path == path) {
                count += std::max(item.StackCount, 0);
            }
        }
        return count;
    }

    bool ClickCurrencyOnTarget(HWND gameWindow, const PluginSDK::Inventory& inventory,
                               const PluginSDK::InventoryItem& currency,
                               const PluginSDK::InventoryItem& target,
                               std::string& reason) const {
        if (IsStoppedOrUnsafe(gameWindow, reason)) {
            return false;
        }
        const float cell = inventory.Grid.CellSize;
        if (!inventory.Grid.Valid || cell <= 0.0f) {
            reason = "Не удалось вычислить координаты инвентаря.";
            return false;
        }

        const float currencyX = inventory.Grid.GridScreenX +
            (currency.SlotX + currency.Width * 0.5f) * cell;
        const float currencyY = inventory.Grid.GridScreenY +
            (currency.SlotY + currency.Height * 0.5f) * cell;
        const float targetX = inventory.Grid.GridScreenX +
            (target.SlotX + target.Width * 0.5f) * cell;
        const float targetY = inventory.Grid.GridScreenY +
            (target.SlotY + target.Height * 0.5f) * cell;

        if (!ClickAt(gameWindow, currencyX, currencyY,
                     MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_RIGHTUP)) {
            reason = "Не удалось выбрать валюту.";
            return false;
        }
        if (!WaitForDelay(gameWindow, 75ms, reason)) {
            reason = "Валюта выбрана, но применение прервано. Верните её в инвентарь вручную. " +
                reason;
            return false;
        }
        if (!ClickAt(gameWindow, targetX, targetY,
                     MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_LEFTUP)) {
            reason = "Валюта выбрана, но предмет не был нажат. Верните её в инвентарь вручную.";
            return false;
        }
        return true;
    }

    void RunCraftChain(std::vector<Slot> targets, CraftChain chain) {
        try {
            if (!ctx()->Game.HasHostAutomationFlag()) {
                const std::string message = "Нужен POEFixer desktop 365 или новее для проверки конкурирующей автоматизации.";
                SetStatus(message);
                RecordHistory(message);
                m_running.store(false);
                return;
            }
            HWND gameWindow = ctx()->Game.GetGameWindow();
            if (!gameWindow || !IsWindow(gameWindow)) {
                const std::string message = "Не удалось найти окно игры.";
                SetStatus(message);
                RecordHistory(message);
                m_running.store(false);
                return;
            }

            std::string stopReason;
            if (!WaitForGameForeground(gameWindow, stopReason)) {
                SetStatus(stopReason);
                RecordHistory(stopReason);
                m_running.store(false);
                return;
            }

            PluginSDK::InventorySnapshot initialInventory;
            const int initialWaitMs = std::max(chain.rerollTimeoutMs, 2000);
            if (!WaitForInventory(initialInventory, chain.inventoryId, 0,
                                  initialWaitMs, false, gameWindow, stopReason)) {
                SetStatus(stopReason);
                RecordHistory(stopReason);
                m_running.store(false);
                return;
            }

            POINT originalCursor{};
            const bool hasOriginalCursor = GetCursorPos(&originalCursor) != FALSE;
            int processedTargets = 0;

            for (Slot targetSlot : targets) {
                if (IsStoppedOrUnsafe(gameWindow, stopReason)) {
                    break;
                }
                if (targetSlot.path.empty()) {
                    const PluginSDK::InventoryItem* selected =
                        FindItemAt(initialInventory.Value, targetSlot.x, targetSlot.y);
                    if (!selected || IsCurrencyItem(*selected)) {
                        stopReason = "По указанной позиции не найден целевой предмет.";
                        break;
                    }
                    targetSlot = MakeSlot(*selected);
                } else if (!FindTarget(initialInventory.Value, targetSlot)) {
                    stopReason = "Предмет группы изменился после выделения области.";
                    break;
                }
                SetStatus("Предмет " + std::to_string(processedTargets + 1) + "/" +
                          std::to_string(targets.size()) + ": проверяю цель.");

                {
                    std::lock_guard<std::mutex> lock(m_targetMutex);
                    m_currentCraftTarget = targetSlot;
                    m_hasCurrentCraftTarget = true;
                }
                int stepIndex = 0;
                int transitionCount = 0;
                const int transitionLimit = std::max(1000,
                    static_cast<int>(chain.steps.size()) * kMaximumStageAttempts);
                bool targetFinished = false;
                bool targetSucceeded = true;
                while (stepIndex >= 0 && stepIndex < static_cast<int>(chain.steps.size()) &&
                       !targetFinished && stopReason.empty()) {
                    if (++transitionCount > transitionLimit) {
                        stopReason = "Достигнут лимит переходов графа. Проверьте циклические связи.";
                        break;
                    }
                    const CraftStep& step = chain.steps[static_cast<size_t>(stepIndex)];
                    int attempts = 0;
                    bool matched = false;
                    const int attemptLimit = step.applyOnce ? 1 : step.maximumAttempts;
                    while (attempts < attemptLimit) {
                        if (IsStoppedOrUnsafe(gameWindow, stopReason)) break;

                        PluginSDK::InventorySnapshot current;
                        if (!WaitForInventory(current, chain.inventoryId, 0,
                                              chain.rerollTimeoutMs, false,
                                              gameWindow, stopReason)) break;
                        const PluginSDK::InventoryItem* target = FindTarget(current.Value, targetSlot);
                        if (!target || IsCurrencyItem(*target)) {
                            stopReason = "Целевой предмет больше не найден в выбранной позиции.";
                            break;
                        }
                        if (!step.applyOnce && HasAllGoals(ctx()->Inventory, target->Address, step.goals)) {
                            matched = true;
                            break;
                        }

                        const PluginSDK::InventoryItem* currency =
                            FindCurrency(current.Value, step.currencyPath);
                        if (!currency) {
                            stopReason = "В инвентаре нет валюты для шага «" + step.name + "».";
                            break;
                        }
                        const int currencyCountBefore = CountCurrency(current.Value, step.currencyPath);
                        const uint64_t previousStamp = current.ScanStamp;
                        if (!ClickCurrencyOnTarget(gameWindow, current.Value,
                                                   *currency, *target, stopReason)) break;
                        ++attempts;
                        if (!WaitForDelay(gameWindow,
                                std::chrono::milliseconds(1000 / chain.craftSpeed), stopReason)) break;

                        PluginSDK::InventorySnapshot after;
                        if (!WaitForInventory(after, chain.inventoryId, previousStamp,
                                              chain.rerollTimeoutMs, true,
                                              gameWindow, stopReason)) break;
                        const int currencyCountAfter = CountCurrency(after.Value, step.currencyPath);
                        if (currencyCountAfter >= currencyCountBefore) {
                            stopReason = "Счётчик валюты не изменился. Крафт остановлен для проверки.";
                            break;
                        }
                        const PluginSDK::InventoryItem* updatedTarget = FindTarget(after.Value, targetSlot);
                        if (!updatedTarget) {
                            stopReason = "Целевой предмет исчез из выбранной позиции.";
                            break;
                        }
                        matched = step.applyOnce || HasAllGoals(
                            ctx()->Inventory, updatedTarget->Address, step.goals);
                        if (matched) break;
                    }

                    if (!stopReason.empty()) break;
                    const int action = matched ? step.successAction : step.failureAction;
                    const int explicitTarget = matched ? step.successTargetIndex : step.failureTargetIndex;
                    targetSucceeded = matched;
                    SetStatus(matched ? "Шаг пройден: " + step.name
                                      : "Условие не выполнено: " + step.name);
                    if (action == kStepActionStop) {
                        if (matched) targetFinished = true;
                        else stopReason = "Остановка на ветке провала шага «" + step.name + "».";
                    } else if (action == kStepActionFinish) {
                        targetFinished = true;
                    } else if (action == kStepActionGoTo) {
                        stepIndex = explicitTarget;
                    } else if (action == kStepActionRepeat) {
                        // Repeat is bounded by the graph transition limit above.
                    } else {
                        ++stepIndex;
                    }
                }

                if (!stopReason.empty()) break;
                ++processedTargets;
                {
                    std::lock_guard<std::mutex> lock(m_targetMutex);
                    if (targetSucceeded) m_completedTargets.push_back(targetSlot);
                    m_hasCurrentCraftTarget = false;
                }
            }

            if (hasOriginalCursor && GetForegroundWindow() == gameWindow &&
                stopReason.empty()) {
                SetCursorPos(originalCursor.x, originalCursor.y);
            }
            if (stopReason.empty()) {
                const std::string message = "Цепочка завершена. Обработано предметов: " +
                    std::to_string(processedTargets);
                SetStatus(message);
                RecordHistory(message);
            } else {
                SetStatus(stopReason);
                RecordHistory(stopReason);
            }
        } catch (const std::exception& exception) {
            const std::string message = std::string("Ошибка выполнения цепочки: ") + exception.what();
            SetStatus(message);
            RecordHistory(message);
        } catch (...) {
            const std::string message = "Неизвестная ошибка выполнения цепочки.";
            SetStatus(message);
            RecordHistory(message);
        }
        m_running.store(false);
    }

    int m_mode = 0;
    int m_inventoryId = kPlayerInventoryId;
    int m_slotX = 0;
    int m_slotY = 0;
    int m_openHotkeyKey = 0;
    int m_openHotkeyModifiers = kModifierControl | kModifierAlt;
    int m_selectAreaHotkeyKey = VK_F6;
    int m_cancelAreaHotkeyKey = VK_F7;
    int m_addItemHotkeyKey = VK_F8;
    int m_removeItemHotkeyKey = VK_F9;
    int m_startHotkeyKey = VK_F10;
    std::atomic<int> m_stopHotkeyKey{ VK_ESCAPE };
    std::atomic<int> m_stopHotkeyModifiers{ 0 };
    bool m_hasStopHotkeySetting = false;
    bool m_openHotkeyWasDown = false;
    bool m_stopHotkeyWasDown = false;
    bool m_selectAreaHotkeyWasDown = false;
    bool m_cancelAreaHotkeyWasDown = false;
    bool m_addItemHotkeyWasDown = false;
    bool m_removeItemHotkeyWasDown = false;
    bool m_startHotkeyWasDown = false;
    bool m_selectingArea = false;
    bool m_draggingArea = false;
    bool m_craftWindowOpen = false;
    bool m_craftWindowTargetValid = false;
    Slot m_craftWindowTarget;
    ImVec2 m_areaStart{};
    ImVec2 m_areaEnd{};
    PluginSDK::Inventory m_selectionGrid;
    std::vector<Slot> m_selectedSlots;
    std::vector<Slot> m_activeCraftTargets;
    mutable std::mutex m_targetMutex;
    std::vector<Slot> m_completedTargets;
    Slot m_currentCraftTarget;
    bool m_hasCurrentCraftTarget = false;
    std::vector<SelectionTemplate> m_templates;
    int m_selectedTemplate = -1;
    std::array<char, 128> m_templateNameBuffer{};
    std::array<char, 160> m_weightTypeBuffer{};
    int m_weightItemLevel = 0;
    std::map<std::string, std::vector<ModWeight>> m_modWeights;
    int m_keyCaptureTarget = kKeyCaptureNone;
    bool m_keyCaptureStarted = false;
    int m_capturedHotkeyKey = 0;
    int m_capturedHotkeyModifiers = 0;
    std::chrono::steady_clock::time_point m_captureLastInput{};
    CraftConfigResult m_chainPreview;
    CraftChain m_editableChain;
    int m_selectedStep = -1;
    int m_editorMode = 0;
    int m_selectedCraftTemplate = -1;
    std::chrono::steady_clock::time_point m_lastSelectionScan{};
    std::chrono::steady_clock::time_point m_lastChainPreview{};

    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_cancelRequested{ false };
    std::thread m_worker;
    mutable std::mutex m_statusMutex;
    mutable std::mutex m_historyMutex;
    std::string m_status;
    std::vector<std::string> m_history;
};

extern "C" PLUGIN_API PluginSDK::Plugin* CreatePlugin() {
    return new AutoCrafterChain();
}

extern "C" PLUGIN_API void DestroyPlugin(PluginSDK::Plugin* plugin) {
    delete plugin;
}

POEFIXER_PLUGIN_INFO(
    "AutoCrafter_Chain",
    "AutoCrafter-Chain",
    "1.1.0",
    "PoeFrixe AutoCraft",
    "Runs configured craft tabs on one item or a selected inventory group.")









