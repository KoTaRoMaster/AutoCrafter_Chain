#define NOMINMAX
#include "imgui.h"
#include "PluginSDK.h"
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <mutex>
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

struct Slot {
    int x = 0;
    int y = 0;
    std::string path;
    std::string baseTypeName;
    std::string uniqueName;
    int itemLevel = 0;
};

struct Goal {
    std::string statKey;
    std::string modId;
    float minimumValue0 = 0.0f;
    float minimumValue1 = 0.0f;
};

struct CraftStep {
    std::string name;
    std::string currencyPath;
    int maximumAttempts = 0;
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

CraftConfigResult LoadCraftChain(const std::filesystem::path& path) {
    CraftConfigResult result;
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        result.error = "Не найден Configs/auto_craft/config.json";
        return result;
    }

    try {
        const json root = json::parse(input);
        ReadInteger(root, "inventoryId", result.chain.inventoryId);
        ReadInteger(root, "craftSpeed", result.chain.craftSpeed);
        ReadInteger(root, "rerollTimeoutMs", result.chain.rerollTimeoutMs);
        ReadInteger(root, "emergencyStopKey", result.chain.emergencyStopKey);

        if (!root.contains("tabs") || !root["tabs"].is_array()) {
            result.error = "В конфигурации auto_craft нет списка tabs";
            return result;
        }

        int tabIndex = 0;
        for (const json& tab : root["tabs"]) {
            ++tabIndex;
            if (result.chain.steps.size() >= kMaximumStageCount) {
                result.error = "Слишком много вкладок в конфигурации auto_craft";
                result.chain.steps.clear();
                return result;
            }

            CraftStep step;
            step.name = ReadString(tab, "name");
            if (step.name.empty()) {
                step.name = "Вкладка " + std::to_string(tabIndex);
            }
            step.currencyPath = ReadString(tab, "currencyPath");
            ReadInteger(tab, "maxCurrency", step.maximumAttempts);
            step.maximumAttempts = std::clamp(step.maximumAttempts, 0, kMaximumStageAttempts);

            bool unsupportedGoal = false;
            if (tab.contains("targetMods") && tab["targetMods"].is_array()) {
                for (const json& target : tab["targetMods"]) {
                    Goal goal;
                    goal.statKey = ReadString(target, "key");
                    goal.modId = ReadString(target, "family");
                    goal.minimumValue0 = ReadFloat(target, "v0");
                    goal.minimumValue1 = ReadFloat(target, "v1");

                    if (goal.statKey.empty() && goal.modId.empty()) {
                        continue;
                    }
                    if (ReadFloat(target, "v2") != 0.0f || ReadFloat(target, "v3") != 0.0f) {
                        unsupportedGoal = true;
                        break;
                    }
                    step.goals.push_back(std::move(goal));
                }
            }

            if (unsupportedGoal || step.currencyPath.empty() ||
                step.maximumAttempts <= 0 || step.goals.empty()) {
                ++result.chain.skippedSteps;
                continue;
            }
            result.chain.steps.push_back(std::move(step));
        }

        if (result.chain.steps.empty()) {
            result.error = "Нет вкладок с валютой, лимитом и целевыми модификаторами";
        }
        result.chain.inventoryId = std::clamp(result.chain.inventoryId, 1, 10000);
        result.chain.craftSpeed = std::clamp(result.chain.craftSpeed, 1, 20);
        result.chain.rerollTimeoutMs = std::clamp(result.chain.rerollTimeoutMs, 100, 10000);
        if (result.chain.emergencyStopKey <= 0 || result.chain.emergencyStopKey > 255) {
            result.chain.emergencyStopKey = VK_ESCAPE;
        }
    } catch (const std::exception& exception) {
        result.error = std::string("Ошибка чтения конфигурации auto_craft: ") + exception.what();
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
             item.UniqueName, item.ItemLevel };
}

bool IsCurrencyItem(const PluginSDK::InventoryItem& item) {
    return item.IsCurrency || item.Path.find("/Currency/") != std::string::npos;
}

bool Intersects(float leftA, float topA, float rightA, float bottomA,
                float leftB, float topB, float rightB, float bottomB) {
    return leftA < rightB && rightA > leftB && topA < bottomB && bottomA > topB;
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
        const CraftConfigResult loaded = LoadCraftChain(HostCraftConfigPath());
        m_inventoryId = loaded.chain.inventoryId;
        SetStatus("Выберите один предмет по ячейке или задайте область группы.");
    }

    void OnDisable() override {
        m_cancelRequested.store(true);
        if (m_worker.joinable()) {
            m_worker.join();
        }
        m_running.store(false);
        m_selectingArea = false;
        ctx()->Overlay.SetWantsOverlayInput(false);
        SaveSettings();
    }

    void DrawSettings() override {
        BindImGui();
        ImGui::TextWrapped(
            "Цепочка берётся из Configs/auto_craft/config.json. Вкладки с целевыми модификаторами выполняются по порядку.");
        ImGui::TextWrapped(
            "Каждый targetMods считается обязательным. Учитываются stat key / mod id и v0 / v1. rules, matchType и tier-поля этой версии SDK не интерпретируются.");
        ImGui::Separator();

        const int previousMode = m_mode;
        ImGui::RadioButton("Один предмет по позиции", &m_mode, 0);
        ImGui::SameLine();
        ImGui::RadioButton("Группа по области", &m_mode, 1);
        bool settingsChanged = m_mode != previousMode;

        if (m_mode == 0) {
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4.0f);
            settingsChanged |= ImGui::InputInt("X ячейки", &m_slotX);
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 4.0f);
            settingsChanged |= ImGui::InputInt("Y ячейки", &m_slotY);
            m_slotX = std::max(0, m_slotX);
            m_slotY = std::max(0, m_slotY);
        } else if (ImGui::Button(m_selectingArea ? "Выбор области активен" : "Выбрать область в игре")) {
            if (!m_running.load()) {
                m_selectingArea = true;
                m_draggingArea = false;
                ctx()->Overlay.SetWantsOverlayInput(true);
                SetStatus("Вернитесь в игру и выделите предметы прямоугольником.");
            }
        }

        ImGui::Text("Выбрано предметов: %d", static_cast<int>(m_selectedSlots.size()));
        if (m_mode == 1 && ImGui::Button("Очистить группу")) {
            m_selectedSlots.clear();
            SaveSettings();
        }

        if (!m_running.load()) {
            if (ImGui::Button("Запустить цепочку")) {
                StartFromCurrentMode();
            }
        } else if (ImGui::Button("Остановить")) {
            m_cancelRequested.store(true);
            SetStatus("Остановка после текущего действия.");
        }

        ImGui::Separator();
        if (settingsChanged) {
            SaveSettings();
        }
        const std::string status = GetStatus();
        ImGui::TextWrapped("%s", status.c_str());
        DrawChainSummary();
    }

    void DrawUI() override {
        BindImGui();
        if (!m_selectingArea || m_running.load()) {
            ctx()->Overlay.SetWantsOverlayInput(false);
            return;
        }

        ctx()->Overlay.SetWantsOverlayInput(true);
        if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) {
            m_selectingArea = false;
            m_draggingArea = false;
            ctx()->Overlay.SetWantsOverlayInput(false);
            SetStatus("Выбор области отменён.");
            return;
        }
        RefreshSelectionGrid();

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
        const ImVec2 mouse = io.MousePos;
        const char* instruction = m_selectionGrid.Grid.Valid
            ? "Перетащите рамку по сетке инвентаря. Отпустите кнопку мыши для подтверждения. Escape отменяет выбор."
            : "Откройте инвентарь персонажа. Escape отменяет выбор.";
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

        ImGui::End();
        ImGui::PopStyleVar();
    }

    void SaveSettings() override {
        try {
            const std::filesystem::path path = SettingsPath();
            std::filesystem::create_directories(path.parent_path());
            const json settings{
                {"mode", m_mode},
                {"slotX", m_slotX},
                {"slotY", m_slotY}
            };
            std::ofstream output(path, std::ios::binary | std::ios::trunc);
            if (output) {
                output << settings.dump(2);
            }
        } catch (...) {
            // Settings are optional. Keep the plugin usable if the profile is read-only.
        }
    }

    bool WantsOverlay() const override { return m_selectingArea; }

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
        } catch (...) {
            SetStatus("Настройки выбора повреждены. Будут использованы значения по умолчанию.");
        }
    }

    void DrawChainSummary() {
        const auto now = std::chrono::steady_clock::now();
        if (now - m_lastChainPreview >= 1s) {
            m_chainPreview = LoadCraftChain(HostCraftConfigPath());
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
            m_selectionGrid.Grid.Valid = false;
            return;
        }
        m_selectionGrid = snapshot.Value;
    }

    void FinishAreaSelection() {
        m_draggingArea = false;
        m_selectingArea = false;
        ctx()->Overlay.SetWantsOverlayInput(false);
        m_selectedSlots.clear();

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
        if (m_worker.joinable()) {
            m_worker.join();
        }
        CraftConfigResult loaded = LoadCraftChain(HostCraftConfigPath());
        if (!loaded.error.empty()) {
            SetStatus(loaded.error);
            return;
        }
        m_inventoryId = loaded.chain.inventoryId;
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
        m_selectingArea = false;
        m_draggingArea = false;
        ctx()->Overlay.SetWantsOverlayInput(false);

        m_cancelRequested.store(false);
        m_emergencyStopKey.store(loaded.chain.emergencyStopKey);
        m_running.store(true);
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
        if (GetAsyncKeyState(m_emergencyStopKey.load()) & 0x8000) {
            reason = "Остановлено аварийной клавишей.";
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
            if (m_cancelRequested.load()) {
                reason = "Остановлено пользователем.";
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
                          int timeoutMs, bool requireNewStamp, std::string& reason) const {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeoutMs);
        while (std::chrono::steady_clock::now() < deadline) {
            if (m_cancelRequested.load()) {
                reason = "Остановлено пользователем.";
                return false;
            }
            if (ctx()->Game.IsHostAutomationActive()) {
                reason = "Остановлено: POEFixer уже управляет вводом.";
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
        std::this_thread::sleep_for(75ms);
        if (IsStoppedOrUnsafe(gameWindow, reason)) {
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
                SetStatus("Нужен POEFixer desktop 365 или новее для проверки конкурирующей автоматизации.");
                m_running.store(false);
                return;
            }
            HWND gameWindow = ctx()->Game.GetGameWindow();
            if (!gameWindow || !IsWindow(gameWindow)) {
                SetStatus("Не удалось найти окно игры.");
                m_running.store(false);
                return;
            }

            std::string stopReason;
            if (!WaitForGameForeground(gameWindow, stopReason)) {
                SetStatus(stopReason);
                m_running.store(false);
                return;
            }

            PluginSDK::InventorySnapshot initialInventory;
            const int initialWaitMs = std::max(chain.rerollTimeoutMs, 2000);
            if (!WaitForInventory(initialInventory, chain.inventoryId, 0,
                                  initialWaitMs, false, stopReason)) {
                SetStatus(stopReason);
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

                for (const CraftStep& step : chain.steps) {
                    int attempts = 0;
                    bool matched = false;
                    while (attempts < step.maximumAttempts) {
                        if (IsStoppedOrUnsafe(gameWindow, stopReason)) {
                            break;
                        }

                        PluginSDK::InventorySnapshot current;
                        if (!WaitForInventory(current, chain.inventoryId, 0,
                                              chain.rerollTimeoutMs, false, stopReason)) {
                            break;
                        }
                        const PluginSDK::InventoryItem* target =
                            FindTarget(current.Value, targetSlot);
                        if (!target || IsCurrencyItem(*target)) {
                            stopReason = "Целевой предмет больше не найден в выбранной позиции.";
                            break;
                        }
                        if (HasAllGoals(ctx()->Inventory, target->Address, step.goals)) {
                            matched = true;
                            break;
                        }

                        const PluginSDK::InventoryItem* currency =
                            FindCurrency(current.Value, step.currencyPath);
                        if (!currency) {
                            stopReason = "В инвентаре нет валюты для шага «" + step.name + "».";
                            break;
                        }

                        const int currencyCountBefore =
                            CountCurrency(current.Value, step.currencyPath);
                        const uint64_t previousStamp = current.ScanStamp;
                        if (!ClickCurrencyOnTarget(gameWindow, current.Value,
                                                   *currency, *target, stopReason)) {
                            break;
                        }
                        ++attempts;
                        std::this_thread::sleep_for(
                            std::chrono::milliseconds(1000 / chain.craftSpeed));

                        PluginSDK::InventorySnapshot after;
                        if (!WaitForInventory(after, chain.inventoryId, previousStamp,
                                              chain.rerollTimeoutMs, true, stopReason)) {
                            break;
                        }
                        const int currencyCountAfter =
                            CountCurrency(after.Value, step.currencyPath);
                        if (currencyCountAfter >= currencyCountBefore) {
                            stopReason = "Счётчик валюты не изменился. Крафт остановлен для проверки.";
                            break;
                        }

                        const PluginSDK::InventoryItem* updatedTarget =
                            FindTarget(after.Value, targetSlot);
                        if (!updatedTarget) {
                            stopReason = "Целевой предмет исчез из выбранной позиции.";
                            break;
                        }
                        if (HasAllGoals(ctx()->Inventory, updatedTarget->Address, step.goals)) {
                            matched = true;
                            break;
                        }
                    }

                    if (!stopReason.empty()) {
                        break;
                    }
                    if (!matched) {
                        stopReason = "Условие шага «" + step.name +
                            "» не достигнуто за заданный лимит.";
                        break;
                    }
                    SetStatus("Шаг завершён: " + step.name);
                }

                if (!stopReason.empty()) {
                    break;
                }
                ++processedTargets;
            }

            if (hasOriginalCursor && GetForegroundWindow() == gameWindow &&
                stopReason.empty()) {
                SetCursorPos(originalCursor.x, originalCursor.y);
            }
            if (stopReason.empty()) {
                SetStatus("Цепочка завершена. Обработано предметов: " +
                          std::to_string(processedTargets));
            } else {
                SetStatus(stopReason);
            }
        } catch (const std::exception& exception) {
            SetStatus(std::string("Ошибка выполнения цепочки: ") + exception.what());
        } catch (...) {
            SetStatus("Неизвестная ошибка выполнения цепочки.");
        }
        m_running.store(false);
    }

    int m_mode = 0;
    int m_inventoryId = kPlayerInventoryId;
    int m_slotX = 0;
    int m_slotY = 0;
    bool m_selectingArea = false;
    bool m_draggingArea = false;
    ImVec2 m_areaStart{};
    ImVec2 m_areaEnd{};
    PluginSDK::Inventory m_selectionGrid;
    std::vector<Slot> m_selectedSlots;
    CraftConfigResult m_chainPreview;
    std::chrono::steady_clock::time_point m_lastSelectionScan{};
    std::chrono::steady_clock::time_point m_lastChainPreview{};

    std::atomic<bool> m_running{ false };
    std::atomic<bool> m_cancelRequested{ false };
    std::atomic<int> m_emergencyStopKey{ VK_ESCAPE };
    std::thread m_worker;
    mutable std::mutex m_statusMutex;
    std::string m_status;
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
    "1.0.0",
    "PoeFrixe AutoCraft",
    "Runs configured craft tabs on one item or a selected inventory group.")









