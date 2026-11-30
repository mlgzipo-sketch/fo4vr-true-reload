#include "Gun.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "SafeMemory.h"
#include "Settings.h"
#include "Log.h"

namespace mrf
{
    using manualreload::runtime::logInfo;
    using manualreload::runtime::logNote;
    using manualreload::runtime::logWarning;

    Gun equippedGun(RE::PlayerCharacter* player) noexcept
    {
        Gun gun;
        auto* process = player ? player->currentProcess : nullptr;
        if (!process || !readable(process, sizeof(RE::AIProcess))) {
            return gun;
        }
        auto* middle = process->middleHigh;
        if (!middle || !readable(middle, sizeof(RE::MiddleHighProcessData))) {
            return gun;
        }
        auto& items = middle->equippedItems;
        if (items.size() > 16) {
            return gun;
        }
        for (auto& item : items) {
            auto* form = item.item.object;
            if (!form || !readable(form, sizeof(RE::TESForm)) || form->GetFormType() != RE::ENUM_FORM_ID::kWEAP) {
                continue;
            }
            gun.weapon = static_cast<RE::TESObjectWEAP*>(form);
            gun.instance = static_cast<RE::TESObjectWEAP::InstanceData*>(item.item.instanceData.get());
            auto* data = item.data.get();
            if (data && readable(data, sizeof(RE::EquippedWeaponData))) {
                gun.data = static_cast<RE::EquippedWeaponData*>(data);
            }
            break;
        }
        return gun;
    }

    std::uint32_t inventoryCount(RE::PlayerCharacter* player, const RE::TESForm* object) noexcept
    {
        auto* list = player ? player->inventoryList : nullptr;
        if (!object || !list || !readable(list, sizeof(RE::BGSInventoryList))) {
            return 0;
        }
        std::uint32_t total = 0;
        for (auto& item : list->data) {
            if (item.object != object) {
                continue;
            }
            for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
                total += stack->count;
            }
        }
        return total;
    }

    // A model file named like a magazine (lower case, without "meshes\\"): "mag" (not "magnum"), "clip", "drum", "cell".

    bool looksLikeMagazine(const std::string& name) noexcept
    {
        const auto slash = name.find_last_of("\\/");
        std::string file = slash == std::string::npos ? name : name.substr(slash + 1);
        for (std::size_t at = file.find("magnum"); at != std::string::npos; at = file.find("magnum")) {
            file.erase(at, 6);
        }
        for (const char* word : { "mag", "clip", "drum", "cell" }) {
            if (file.find(word) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    // The magazine the equipped gun wears: its magazine mod's model, looked up in kMagModels (-1: none of ours).

    int magazineKindOf(RE::PlayerCharacter* player, const RE::TESForm* weapon, std::string& model) noexcept
    {
        auto* list = player ? player->inventoryList : nullptr;
        if (!weapon || !list || !readable(list, sizeof(RE::BGSInventoryList))) {
            return -1;
        }
        std::string generic;
        for (auto& item : list->data) {
            if (item.object != weapon) {
                continue;
            }
            for (auto* stack = item.stackData.get(); stack; stack = stack->nextStack.get()) {
                if (!stack->IsEquipped()) {
                    continue;
                }
                auto* extra = stack->extra.get();
                auto* instance = extra ? static_cast<RE::BGSObjectInstanceExtra*>(extra->GetByType(RE::EXTRA_DATA_TYPE::kObjectInstance)) : nullptr;
                if (!instance || !instance->values) {
                    continue;
                }
                for (const auto& entry : instance->GetIndexData()) {
                    auto* form = RE::TESForm::GetFormByID(entry.objectID);
                    if (!form || form->GetFormType() != RE::ENUM_FORM_ID::kOMOD) {
                        continue;
                    }
                    auto* mod = static_cast<RE::BGSMod::Attachment::Mod*>(form);
                    const char* path = static_cast<RE::TESModel&>(static_cast<RE::BGSModelMaterialSwap&>(*mod)).GetModel();
                    if (!path || !*path) {
                        continue;
                    }
                    std::string name = path;
                    for (auto& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (name.rfind("meshes\\", 0) == 0) name = name.substr(7);
                    if (name == "weapons\\combatshotgun\\combatriflemagsmall.nif") {
                        model = path;
                        return 4;   // the combat rifle's small magazine: handled (and spawned) as its medium one
                    }
                    for (std::size_t i = 0; i < kMagModels.size(); ++i) {
                        if (name == kMagModels[i]) {
                            model = path;
                            return static_cast<int>(i);
                        }
                    }
                    if (generic.empty() && looksLikeMagazine(name)) {
                        generic = path;
                    }
                    note("Weapon mod %08X: '%s'", form->GetFormID(), path);
                }
            }
        }
        if (!generic.empty()) {
            model = generic;
            return kGenericKind;   // a gun of another mod: its magazine mod's own model is the real magazine
        }
        return -1;
    }

    std::uint32_t capacityOf(const Gun& gun) noexcept
    {
        if (gun.instance && readable(gun.instance, sizeof(RE::TESObjectWEAP::InstanceData))) {
            return gun.instance->ammoCapacity;
        }
        return 0;
    }

    std::string zonesFileOf(std::uint32_t weapon) noexcept
    {
        char path[260];
        std::snprintf(path, sizeof(path), "Data/F4SE/Plugins/ManualReloadF_zones/%08X.txt", weapon);
        try {
            std::error_code error;
            if (std::filesystem::exists(path, error) || (weapon >> 24) == 0) {
                return path;
            }
            // a gun of a DLC or another mod: its form id hangs on the load order, so the file shipped with the mod is named
            // by its plugin and its id inside it (DLCCoast.esm_010B81.txt)
            const auto* form = RE::TESForm::GetFormByID(weapon);
            const auto* file = form ? form->GetFile(0) : nullptr;
            if (!file) {
                return path;
            }
            const std::uint32_t local = file->IsLight() ? (weapon & 0xFFFu) : (weapon & 0xFFFFFFu);
            const std::string name(file->GetFilename());
            char other[260];
            std::snprintf(other, sizeof(other), "Data/F4SE/Plugins/ManualReloadF_zones/%s_%06X.txt", name.c_str(), local);
            if (std::filesystem::exists(other, error)) {
                return other;
            }
        } catch (...) {
        }
        return path;
    }

    RE::NiAVObject* weaponRoot(RE::PlayerCharacter* player) noexcept
    {
        // VR draws the gun on the first person skeleton.
        RE::NiAVObject* roots[2]{ player->firstPerson3D.get(), player->Get3D() };
        // a gun with no magazine node (the harpoon gun) is found by its bolt
        for (const char* part : { "WeaponMagazine", "WeaponBolt" })
        for (auto* root : roots) {
            if (auto* magazine = findNamed(root, part)) {
                // climb to the node called "Weapon" so the dump shows the whole gun
                RE::NiAVObject* at = magazine;
                for (int i = 0; i < 12 && at; ++i) {
                    if (nodeName(at) == "Weapon") {
                        return at;
                    }
                    auto* parent = at->parent;
                    at = looksLikeObject(parent) ? parent : nullptr;
                }
                return magazine->parent;
            }
        }
        return nullptr;
    }

    void dumpTree(RE::NiAVObject* root) noexcept
    {
        int lines = 0;
        forEachNode(root, [&](RE::NiAVObject* object, int depth) {
            if (depth > g_settings.dumpDepth || lines > 150) {
                return false;
            }
            ++lines;
            const auto& t = object->local.translate;
            char message[200]{};
            std::snprintf(message, sizeof(message), "  %*s%s%s  local (%.2f, %.2f, %.2f)%s",
                depth * 2, "", nodeName(object).c_str(), object->IsNode() ? "" : " [geom]", t.x, t.y, t.z,
                (object->flags.flags & 1ull) ? " culled" : "");
            logNote(message);
            return true;
        });
    }

    bool isFormOf(const RE::TESForm* form, std::uint32_t localId, const char* plugin) noexcept
    {
        if (!form) {
            return false;
        }
        auto* data = RE::TESDataHandler::GetSingleton();
        const auto* wanted = data ? data->LookupForm(localId, plugin) : nullptr;
        return wanted && wanted->GetFormID() == form->GetFormID();
    }
}
