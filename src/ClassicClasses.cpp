/*
 * mod-classic-classes - the classic classes next to the classes of Conquest of Azeroth.
 * Released under GNU AGPL v3: https://github.com/azerothcore/azerothcore-wotlk/blob/master/LICENSE-AGPL3
 *
 * Conquest of Azeroth plays the classic classes the way Ascension's Warcraft Reborn realms did - their Reborn spells,
 * trainers, talents and summons - but only on a realm that offers nothing else (CoA.ClassModel = "wcr"). The core
 * patch of this module (patches/core-classic-classes.patch) lets a Conquest of Azeroth realm offer them too, while
 * ClassicClasses.Enable is on. This file decides which of them can be created: the Death Knight never (his spells
 * begin at 55), the others as ClassicClasses.Classes says.
 */

#include "Chat.h"
#include "Config.h"
#include "DBCStores.h"
#include "DatabaseEnv.h"
#include "Log.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SharedDefines.h"
#include "SpellMgr.h"
#include "StringConvert.h"
#include "Tokenize.h"
#include "World.h"

#include <algorithm>
#include <array>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace
{
    constexpr uint32 Bit(uint32 classId) { return 1u << (classId - 1); }

    // The classic classes a character can be created in: all of them but the Death Knight.
    constexpr uint32 PLAYABLE = Bit(CLASS_WARRIOR) | Bit(CLASS_PALADIN) | Bit(CLASS_HUNTER) | Bit(CLASS_ROGUE) |
        Bit(CLASS_PRIEST) | Bit(CLASS_SHAMAN) | Bit(CLASS_MAGE) | Bit(CLASS_WARLOCK) | Bit(CLASS_DRUID);
    constexpr uint32 ALL_CLASSIC = PLAYABLE | Bit(CLASS_DEATH_KNIGHT);

    char const* Name(uint32 classId)
    {
        switch (classId)
        {
            case CLASS_WARRIOR: return "Warrior";
            case CLASS_PALADIN: return "Paladin";
            case CLASS_HUNTER: return "Hunter";
            case CLASS_ROGUE: return "Rogue";
            case CLASS_PRIEST: return "Priest";
            case CLASS_DEATH_KNIGHT: return "Death Knight";
            case CLASS_SHAMAN: return "Shaman";
            case CLASS_MAGE: return "Mage";
            case CLASS_WARLOCK: return "Warlock";
            case CLASS_DRUID: return "Druid";
            default: return "?";
        }
    }

    /// The classic classes ClassicClasses.Classes lets players create, as a class mask.
    uint32 Wanted()
    {
        std::string const list = sConfigMgr->GetOption<std::string>("ClassicClasses.Classes", "1 2 3 4 5 7 8 9 11");
        uint32 mask = 0;
        for (std::string_view token : Acore::Tokenize(list, ' ', false))
            if (Optional<uint32> classId = Acore::StringTo<uint32>(token))
                if (*classId >= 1 && *classId <= 11 && (Bit(*classId) & ALL_CLASSIC))
                    mask |= Bit(*classId);
        if (mask & Bit(CLASS_DEATH_KNIGHT))
            LOG_WARN("module", "mod-classic-classes: the Death Knight cannot be played - his spells begin at 55; left out");
        return mask & PLAYABLE;
    }

    // Percent of their base health the classic classes get on top (ClassicClasses.BaseHealthBonus), read at config load.
    uint32 healthBonus = 0;

    // What CoA.ClassLevelSixtyStats gives the classes of Conquest of Azeroth at 60: a base health of 3440 on average
    // (2917 to 4220, coa.bisbeard.com x1.2) where the classic classes have 1480 (1370 to 1689), so 130% more.
    constexpr uint32 MATCHING_HEALTH_BONUS = 130;
}

/// The classes of Conquest of Azeroth got far more base health (CoA.ClassLevelSixtyStats in coa.conf); the classic
/// classes get a share of their own base health on top, so they are not left behind, above all against players.
class ClassicClassesHealth : public PlayerScript
{
public:
    ClassicClassesHealth() : PlayerScript("ClassicClassesHealth", { PLAYERHOOK_ON_AFTER_UPDATE_MAX_HEALTH }) { }

    void OnPlayerAfterUpdateMaxHealth(Player* player, float& value) override
    {
        if (healthBonus && player->getClass() <= CLASS_DRUID && (Bit(player->getClass()) & ALL_CLASSIC))
            value += float(player->GetCreateHealth()) * float(healthBonus) / 100.0f;
    }
};

/// Resilient Constitution (spell 552011) is the class passive of the classes of Conquest of Azeroth that lowers the
/// damage taken from players and their pets (CoA.ResilientConstitution.* in coa.conf). The classic classes learn it
/// too while ClassicClasses.ResilientConstitution is on, and lose it again when it is turned off.
class ClassicClassesResilience : public PlayerScript
{
public:
    ClassicClassesResilience() : PlayerScript("ClassicClassesResilience",
        { PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_LEVEL_CHANGED }) { }

    void OnPlayerLogin(Player* player) override { Grant(player); }
    void OnPlayerLevelChanged(Player* player, uint8 /*oldLevel*/) override { Grant(player); }

private:
    static constexpr uint32 RESILIENT_CONSTITUTION = 552011;
    static constexpr uint32 REBORN_SKILL_OFFSET = 11000;
    static constexpr uint32 REBORN_SPELL_OFFSET = 1100000;

    /// Warcraft Reborn puts a class's spells on its own class skill lines (Arms 11026, Fury 11256, ...), and the
    /// trainer and the spellbook show a Reborn spell only on a line the character knows. The core hands the lines
    /// out through SkillRaceClassInfo, which misses some races (a Kul Tiran warrior had no Fury), so every Reborn
    /// line holding a copy (spell + 1100000) of one of the class's stock spells is given here, whatever the race.
    static std::vector<uint32> const& RebornSkills(uint8 classId)
    {
        static std::array<std::vector<uint32>, MAX_CLASSES> lines;
        static std::once_flag once;
        std::call_once(once, []
        {
            // per Reborn line, how many of its copies come from each class's stock lines: a line goes to the class
            // most of its spells come from (one Hunter spell sits on the Warrior's Protection)
            std::map<uint32, std::array<uint32, MAX_CLASSES>> counts;
            for (SkillLineAbilityEntry const* ability : sSkillLineAbilityStore)
            {
                SkillLineEntry const* line = sSkillLineStore.LookupEntry(ability->SkillLine);
                if (ability->SkillLine < REBORN_SKILL_OFFSET || ability->Spell <= REBORN_SPELL_OFFSET || !line ||
                    line->categoryId != SKILL_CATEGORY_CLASS)
                    continue;
                SkillLineAbilityMapBounds const stock =
                    sSpellMgr->GetSkillLineAbilityMapBounds(ability->Spell - REBORN_SPELL_OFFSET);
                for (auto itr = stock.first; itr != stock.second; ++itr)
                {
                    SkillLineEntry const* stockLine = sSkillLineStore.LookupEntry(itr->second->SkillLine);
                    if (!stockLine || stockLine->categoryId != SKILL_CATEGORY_CLASS)
                        continue;
                    for (SkillRaceClassInfoEntry const* info : sSkillRaceClassInfoStore)
                        if (info->SkillID == itr->second->SkillLine && info->ClassMask &&
                            (info->ClassMask & PLAYABLE) != PLAYABLE)
                            for (uint8 cls = CLASS_WARRIOR; cls <= CLASS_DRUID; ++cls)
                                if (info->ClassMask & Bit(cls))
                                    ++counts[ability->SkillLine][cls];
                }
            }
            for (auto const& [skillId, perClass] : counts)
            {
                uint32 const most = *std::max_element(perClass.begin(), perClass.end());
                for (uint8 cls = CLASS_WARRIOR; cls <= CLASS_DRUID; ++cls)
                    if (most && perClass[cls] == most)
                        lines[cls].push_back(skillId);
            }
        });
        return lines[classId];
    }

    static void LearnRebornSkills(Player* player)
    {
        if (!sConfigMgr->GetOption<bool>("ClassicClasses.Enable", true))
            return;
        for (uint32 skillId : RebornSkills(player->getClass()))
            if (!player->HasSkill(skillId))
                player->SetSkill(skillId, 0, 1, 1);
    }

    static void Grant(Player* player)
    {
        if (player->getClass() > CLASS_DRUID || !(Bit(player->getClass()) & ALL_CLASSIC))
            return;
        LearnRebornSkills(player);
        if (!sSpellMgr->GetSpellInfo(RESILIENT_CONSTITUTION))
            return;
        bool const wanted = sConfigMgr->GetOption<bool>("ClassicClasses.ResilientConstitution", true);
        if (wanted && !player->HasSpell(RESILIENT_CONSTITUTION))
            player->learnSpell(RESILIENT_CONSTITUTION);
        else if (!wanted && player->HasSpell(RESILIENT_CONSTITUTION))
            player->removeSpell(RESILIENT_CONSTITUTION, SPEC_MASK_ALL, false);
    }
};

/// Whether a spell fits a character, the core asks SkillRaceClassInfo for the spell's skill line; a line whose rows all
/// leave out the race hides all of its spells at the trainer and in the Book of Ascension. A Kul Tiran warrior (race 16)
/// saw no Reborn Fury (11256) spell, whose second row is for Hunters and Rogues; the Reborn class lines (11000 and up)
/// and their spells are opened to every race here.
static void OpenRebornLinesToAllRaces()
{
    uint32 rows = 0, abilities = 0;
    for (SkillRaceClassInfoEntry const* info : sSkillRaceClassInfoStore)
    {
        SkillLineEntry const* line = sSkillLineStore.LookupEntry(info->SkillID);
        if (info->SkillID >= 11000 && info->RaceMask && line && line->categoryId == SKILL_CATEGORY_CLASS)
        {
            const_cast<SkillRaceClassInfoEntry*>(info)->RaceMask = 0;
            ++rows;
        }
    }
    for (SkillLineAbilityEntry const* ability : sSkillLineAbilityStore)
    {
        SkillLineEntry const* line = sSkillLineStore.LookupEntry(ability->SkillLine);
        if (ability->SkillLine >= 11000 && ability->RaceMask && line && line->categoryId == SKILL_CATEGORY_CLASS)
        {
            const_cast<SkillLineAbilityEntry*>(ability)->RaceMask = 0;
            ++abilities;
        }
    }
    LOG_INFO("module", "mod-classic-classes: Warcraft Reborn class lines open to every race ({} skill rows, {} spells)",
        rows, abilities);
}

class ClassicClassesWorld : public WorldScript
{
public:
    ClassicClassesWorld() : WorldScript("ClassicClassesWorld", { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_STARTUP }) { }

    /// The core reads CharacterCreating.Disabled.ClassMask from worldserver.conf just before this; the classic classes
    /// not offered are added to it. mod-playerbots creates its random bots by the same mask.
    void OnAfterConfigLoad(bool /*reload*/) override
    {
        uint32 mask = sWorld->getIntConfig(CONFIG_CHARACTER_CREATING_DISABLED_CLASSMASK);
        bool const enabled = sConfigMgr->GetOption<bool>("ClassicClasses.Enable", true);
        uint32 const wanted = enabled ? Wanted() : 0;
        mask |= ALL_CLASSIC & ~wanted;
        // The Hero (class 10) is the free-pick class of a realm with CoA.ClassModel = "hero". Elsewhere nobody can
        // play him, and mod-playerbots, once it may create other classes than those of CoA, would make random bots
        // of him that it cannot give talents to - the world server stops at the first of them.
        std::string const model = sConfigMgr->GetOption<std::string>("CoA.ClassModel", "coa");
        if (model != "hero")
            mask |= Bit(CLASS_HERO);
        sWorld->setIntConfig(CONFIG_CHARACTER_CREATING_DISABLED_CLASSMASK, mask);

        int32 const bonus = sConfigMgr->GetOption<int32>("ClassicClasses.BaseHealthBonus", -1);
        if (bonus < 0)
            healthBonus = sConfigMgr->GetOption<bool>("CoA.ClassLevelSixtyStats.Enable", false) ? MATCHING_HEALTH_BONUS : 0;
        else
            healthBonus = std::min<uint32>(uint32(bonus), 500);
        if (healthBonus)
            LOG_INFO("module", "mod-classic-classes: the classic classes have {}% more base health", healthBonus);

        if (!enabled)
        {
            LOG_INFO("module", "mod-classic-classes: off - only the classes of Conquest of Azeroth can be created");
            return;
        }
        if (model != "coa")
            LOG_WARN("module", "mod-classic-classes: CoA.ClassModel is \"{}\" in coa.conf; the classic classes are offered next to "
                "the classes of Conquest of Azeroth only with \"coa\"", model);

        std::string names;
        for (uint32 classId = CLASS_WARRIOR; classId <= CLASS_DRUID; ++classId)
            if (wanted & Bit(classId))
                names += std::string(names.empty() ? "" : ", ") + Name(classId);
        LOG_INFO("module", "mod-classic-classes: classic classes next to Conquest of Azeroth: {}", names.empty() ? "none" : names);
    }

    /// Random bots of the Hero made before this module kept mod-playerbots from making them: removed before the bots
    /// come into the world, since the first of them would stop the world server.
    void OnStartup() override
    {
        if (sConfigMgr->GetOption<bool>("ClassicClasses.Enable", true))
            OpenRebornLinesToAllRaces();
        if (sConfigMgr->GetOption<std::string>("CoA.ClassModel", "coa") == "hero")
            return;
        std::string const prefix = sConfigMgr->GetOption<std::string>("AiPlayerbot.RandomBotAccountPrefix", "rndbot");
        if (prefix.empty())
            return;
        QueryResult accounts = LoginDatabase.Query("SELECT id FROM account WHERE username LIKE '{}%'", prefix);
        if (!accounts)
            return;
        std::string ids;
        do
            ids += (ids.empty() ? "" : ",") + std::to_string((*accounts)[0].Get<uint32>());
        while (accounts->NextRow());
        QueryResult heroes = CharacterDatabase.Query("SELECT guid, account FROM characters WHERE class = {} AND account IN ({})",
            uint32(CLASS_HERO), ids);
        if (!heroes)
            return;
        uint32 removed = 0;
        do
        {
            Field* fields = heroes->Fetch();
            Player::DeleteFromDB(fields[0].Get<uint32>(), fields[1].Get<uint32>(), false, true);
            ++removed;
        } while (heroes->NextRow());
        LOG_INFO("module", "mod-classic-classes: removed {} random bot(s) of the Hero class, which only a free-pick realm plays", removed);
    }
};

void AddSC_classic_classes()
{
    new ClassicClassesWorld();
    new ClassicClassesHealth();
    new ClassicClassesResilience();
}
