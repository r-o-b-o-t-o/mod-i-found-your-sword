#include "AchievementMgr.h"
#include "AP_Character.h"
#include "AP_Log.h"
#include "AP_PlayerPosition.h"
#include "AP_StoneShop.h"
#include "AP_Traps.h"
#include "ArchipelaWoW.h"
#include "ByteBuffer.h"
#include "Chat.h"
#include "Containers.h"
#include "Creature.h"
#include "database/AP_Database.h"
#include "database/AP_DatabaseConnection.h"
#include "DatabaseEnv.h"
#include "DatabaseEnvFwd.h"
#include "DBCEnums.h"
#include "DBCStores.h"
#include "DBCStructure.h"
#include "Define.h"
#include "Errors.h"
#include "Field.h"
#include "fmt/format.h"
#include "GameTime.h"
#include "GossipDef.h"
#include "Item.h"
#include "items/AP_Gear.h"
#include "items/AP_GearPool.h"
#include "items/AP_ItemsContainer.h"
#include "items/AP_Progressive.h"
#include "items/AP_Spells.h"
#include "items/AP_Traps.h"
#include "items/AP_Zones.h"
#include "ItemTemplate.h"
#include "LFGMgr.h"
#include "Mail.h"
#include "Map.h"
#include "network/AP_Client.h"
#include "nlohmann/json.hpp"
#include "NPCPackets.h"
#include "ObjectMgr.h"
#include "Optional.h"
#include "Pet.h"
#include "Player.h"
#include "QuestDef.h"
#include "Random.h"
#include "SharedDefines.h"
#include "Spell.h"
#include "SpellAuras.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "Trainer.h"
#include "Unit.h"
#include "UpdateData.h"
#include "UpdateFields.h"
#include "UpdateMask.h"
#include "WorldPacket.h"

#include <algorithm>
#include <boost/uuid/random_generator.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <chrono>
#include <cstdint>
#include <exception>
#include <iterator>
#include <limits>
#include <list>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#define sConfig sArchipelaWoW->GetConfig()
constexpr auto AP_GAME_NAME = "World of Warcraft";
constexpr uint32 TRESPASSER_SPELL_ID = 73536; // Trespasser - spell with teleport visual effect and short stun, used when player tries to enter a locked zone
constexpr uint32 TELEPORT_SPELL_ID = 7141; // Simple Teleport - visual effect, used when teleporting with the Archipelago Stone
// "Archipelago Movement Speed", the serverside-only passive the module adds to `spell_dbc`. It is
// passive, so the client is never told about it and never has to know the id.
constexpr uint32 MOVEMENT_SPEED_SPELL_ID = 100500;
// Stands in until the slot sends its own, which it does before any item can arrive
constexpr uint8 DEFAULT_GEAR_REWARD_LEVEL_WINDOW = 3;
// Stands in for the taught list of an entry the slot does not carry, so GrantSpell can bind a
// reference either way
static const std::vector<uint32> EMPTY_SPELL_LIST;
// The marker Archipelago's own command processor looks for at the start of a Say command.
// The module's in-game prefix is configurable, this one is not: it is what the server understands.
constexpr char AP_COMMAND_MARKER = '!';
// How many relayed lines can be waiting for their echo at once. Only ever more than a couple
// when the room is echoing slowly, and a dropped entry costs nothing but a duplicated line.
constexpr size_t MAX_PENDING_CHAT_ECHOES = 16;
// archipelawow_world_014_divination_scroll.sql
constexpr uint32 SCROLL_OF_DIVINATION_ITEM_ID = 4427;
// archipelawow_world_015_insight_tome.sql
constexpr uint32 TOME_OF_INSIGHT_ITEM_ID = 1335;
// archipelawow_world_016_soulstone.sql
constexpr uint32 SOULSTONE_ITEM_ID = 2767;
// The filler and shop price options' defaults, standing in for seeds generated before the apworld had them
constexpr uint32 DEFAULT_SCROLL_OF_DIVINATION_HINTS = 3;
// Percent of the experience to the next Archipelago level
constexpr uint32 DEFAULT_TOME_OF_INSIGHT_EXPERIENCE = 25;
constexpr uint32 DEFAULT_SOULSTONE_DURATION_MINUTES = 60;
// Percent of a Gold Pouch's usual amount
constexpr uint32 DEFAULT_GOLD_POUCH_MULTIPLIER = 100;
// Percent of the Stone Shop's own prices
constexpr uint32 DEFAULT_SHOP_PRICE_MULTIPLIER = 100;
// The randomize_level_ups option's values
constexpr uint32 LEVEL_UPS_SHUFFLED = 1;
constexpr uint32 LEVEL_UPS_PROGRESSIVE_LEVEL_CAP = 2;
// Soulstone Resurrection's own range
constexpr float SOULSTONE_RANGE = 30.0f;

struct SoulstoneRank
{
    uint8 level;
    uint32 auraSpellId;
};

// The Soulstone Resurrection auras, by the level a warlock first creates each one's soulstone at. The
// core offers the self-resurrection for these ids alone (Player::GetResurrectionSpellId), and the
// higher ranks bring the character back with more health and mana.
constexpr SoulstoneRank SOULSTONE_RANKS[] = {
    { 18, 20707 },
    { 30, 20762 },
    { 40, 20763 },
    { 50, 20764 },
    { 60, 20765 },
    { 70, 27239 },
    { 76, 47883 },
};
// How long the traps wait once the character is done teleporting
constexpr std::chrono::milliseconds TRAP_DELAY_AFTER_TELEPORT(3 * IN_MILLISECONDS);
// LocationScouts' create_as_hint: hint the locations, and announce only the hints that are new
constexpr int CREATE_AS_HINT_ANNOUNCE_NEW = 2;

namespace ModArchipelaWoW
{
    AP_Character::AP_Character(Player* player, std::string slot) :
        player(player),
        apStone(this),
        slot(slot),
        itemIndex(-1),
        countedItemIndex(-1),
        lastDeathTime(-1.0),
        deathLinkEnabled(false),
        itemsSynced(false),
        run(true),
        tags(),
        items(),
        locations(),
        unlockedZones(),
        grantedSpells(),
        receivedGlyphs(),
        checkedLocations(),
        progressiveCounts(),
        lastUnlockedPosition(player->GetMapId(), player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetOrientation()),
        nextLockedZoneCheck(GameTime::GetGameTime() + std::chrono::seconds(6)),
        nextSave(GameTime::GetGameTime() + std::chrono::seconds(15)),
        goalAchievementId(0),
        gearRewardLevelWindow(DEFAULT_GEAR_REWARD_LEVEL_WINDOW),
        scrollOfDivinationHints(DEFAULT_SCROLL_OF_DIVINATION_HINTS),
        tomeOfInsightExperience(DEFAULT_TOME_OF_INSIGHT_EXPERIENCE),
        soulstoneDurationMinutes(DEFAULT_SOULSTONE_DURATION_MINUTES),
        goldPouchMultiplier(DEFAULT_GOLD_POUCH_MULTIPLIER),
        shopPriceMultiplier(DEFAULT_SHOP_PRICE_MULTIPLIER),
        casterHeirlooms(false),
        allArmorTypes(false),
        casterWorldBuffs(false),
        casterWeapons(false),
        pendingWorldBuffs(0),
        pendingTraps(),
        trapsHeldUntil(0),
        bombRun(),
        heirloomWeapons(),
        heirloomWeaponsSent(0),
        heirloomWeaponSenders(),
        maxLevel(0),
        progressiveLevelCap(false),
        levelCapItems(0),
        apLevel(1),
        apExp(0),
        xpForLevel(0),
        goalCompleted(false),
        friendTeleportUnlocked(false),
        missedProgressCaughtUp(false),
        experienceBarStale(false),
        grantingSpell(0),
        pendingChatEchoes()
    {
        ASSERT_NOTNULL(player);
        ASSERT_NOTNULL(player->GetSession());

        uuid = GenerateUUID();
        InitExperience();
        LoadPreferences();
    }

    AP_Character::AP_Character(Player* player, std::string uuid, std::string slot, int itemIndex, uint8 apLevel, uint32 apExp, bool goalCompleted) :
        AP_Character(player, slot)
    {
        this->uuid = uuid;
        this->itemIndex = itemIndex;
        this->apLevel = apLevel;
        this->apExp = apExp;
        this->goalCompleted = goalCompleted;

        // The delegated constructor ran this on the defaults; the real values are in now.
        InitExperience();
    }

    AP_Character::~AP_Character()
    {
        if (ap)
        {
            ap->Reset();
        }
    }

    bool AP_Character::Update()
    {
        // Whatever the core sent over the bar has gone out by now, so ours lands on top.
        if (experienceBarStale)
        {
            experienceBarStale = false;
            SendExperienceBar();
        }

        if (run)
        {
            if (!ap)
            {
                CreateAPClient();
            }

            if (GameTime::GetGameTime() >= nextSave)
            {
                SaveToDatabase();
            }

            CheckIsInLockedZone();
            SavePosition();
            SpringPendingTraps();
            if (bombRun && !Traps::UpdateBombRun(player, *bombRun))
            {
                bombRun.reset();
            }
            ap->Poll();
        }

        return run;
    }

    const Items::ItemsContainer& AP_Character::GetItemsContainer() const
    {
        return items;
    }

    const Locations::LocationsContainer& AP_Character::GetLocationsContainer() const
    {
        return locations;
    }

    Player* AP_Character::GetPlayer()
    {
        return player;
    }

    const Network::Client* AP_Character::GetClient() const
    {
        return ap.get();
    }

    std::string AP_Character::GetItemName(int64 itemId) const
    {
        if (!ap)
        {
            return "";
        }
        return ap->GetItemName(itemId, AP_GAME_NAME);
    }

    bool AP_Character::IsZoneUnlocked(uint32 zoneId) const
    {
        return unlockedZones.contains(zoneId);
    }

    bool AP_Character::IsZoneLocked(uint32 zoneId) const
    {
        return items.zones.IsRestricted(zoneId) && !IsZoneUnlocked(zoneId);
    }

    bool AP_Character::IsDungeonLocked(uint32 mapId) const
    {
        // Random dungeon entries have map 0, which the Eastern Kingdoms zones' items also teleport to
        const MapEntry* map = sMapStore.LookupEntry(mapId);
        if (!map || !map->Instanceable())
        {
            return false;
        }

        // A dungeon's zone item teleports inside it, so its destination is the dungeon's map
        for (auto it = items.zones.Begin(); it != items.zones.End(); ++it)
        {
            const Items::ZoneItem& zone = it->second;
            if (zone.map == mapId)
            {
                return IsZoneLocked(zone.id);
            }
        }

        return false;
    }

    bool AP_Character::IsFriendTeleportUnlocked() const
    {
        return friendTeleportUnlocked;
    }

    const std::unordered_set<uint32>& AP_Character::GetReceivedGlyphs() const
    {
        return receivedGlyphs;
    }

    bool AP_Character::IsHybrid() const
    {
        uint8 playerClass = player->getClass();
        return playerClass == CLASS_PALADIN || playerClass == CLASS_SHAMAN || playerClass == CLASS_DRUID;
    }

    bool AP_Character::PrefersCasterHeirlooms() const
    {
        return IsHybrid() && casterHeirlooms;
    }

    void AP_Character::ToggleCasterHeirlooms()
    {
        casterHeirlooms = !casterHeirlooms;
        SavePreferences();
    }

    bool AP_Character::PrefersAllArmorTypes() const
    {
        return IsHybrid() && allArmorTypes;
    }

    void AP_Character::ToggleAllArmorTypes()
    {
        allArmorTypes = !allArmorTypes;
        SavePreferences();
    }

    bool AP_Character::WantsHeldOffHands() const
    {
        switch (player->getClass())
        {
            case CLASS_WARRIOR:
            case CLASS_ROGUE:
            case CLASS_DEATH_KNIGHT:
                return false;
            case CLASS_PALADIN:
            case CLASS_SHAMAN:
            case CLASS_DRUID:
                return PrefersCasterWeapons();
            default:
                return true;
        }
    }

    bool AP_Character::PrefersCasterWeapons() const
    {
        return IsHybrid() && casterWeapons;
    }

    void AP_Character::ToggleCasterWeapons()
    {
        casterWeapons = !casterWeapons;
        SavePreferences();
    }

    uint8 AP_Character::GetMaxLevel() const
    {
        return maxLevel;
    }

    uint8 AP_Character::GetLevelCap() const
    {
        if (!progressiveLevelCap)
        {
            return maxLevel;
        }

        return static_cast<uint8>(std::min<uint32>(maxLevel, 1 + levelCapItems));
    }

    uint8 AP_Character::GetGoalLevel() const
    {
        // The level goals are the Level 10 to Level 80 achievements, 6 to 13.
        return goalAchievementId >= 6 && goalAchievementId <= 13 ? maxLevel : 0;
    }

    bool AP_Character::PrefersCasterWorldBuffs() const
    {
        return IsHybrid() && casterWorldBuffs;
    }

    void AP_Character::ToggleCasterWorldBuffs()
    {
        casterWorldBuffs = !casterWorldBuffs;
        SavePreferences();
    }

    uint32 AP_Character::GetHeirloomWeapon(uint8 slot) const
    {
        const Items::Heirlooms& heirlooms = items.heirlooms;
        if (slot >= heirlooms.weaponSlots)
        {
            return 0;
        }

        // Nothing to choose: mages and warlocks only have the staff.
        if (heirlooms.weaponChoices.size() == 1)
        {
            return heirlooms.weaponChoices.front();
        }

        return heirloomWeapons[slot];
    }

    void AP_Character::SetHeirloomWeapon(uint8 slot, uint32 itemId)
    {
        const std::vector<uint32>& choices = items.heirlooms.weaponChoices;
        if (slot >= items.heirlooms.weaponSlots || IsHeirloomWeaponSent(slot) || std::ranges::find(choices, itemId) == choices.end())
        {
            return;
        }

        heirloomWeapons[slot] = itemId;
        SavePreferences();
        SendPendingHeirloomWeapons();
    }

    bool AP_Character::IsHeirloomWeaponSent(uint8 slot) const
    {
        return slot < heirloomWeaponsSent;
    }

    uint32 AP_Character::GetPendingHeirloomWeapons() const
    {
        uint32 arrived = std::min<uint32>(static_cast<uint32>(heirloomWeaponSenders.size()), items.heirlooms.weaponSlots);
        return arrived > heirloomWeaponsSent ? arrived - heirloomWeaponsSent : 0;
    }

    void AP_Character::Teleport(const Items::ZoneItem& zone)
    {
        if (IsZoneUnlocked(zone.id))
        {
            player->TeleportTo(zone.map, zone.x, zone.y, zone.z, zone.o);
            player->CastSpell(player, TELEPORT_SPELL_ID, true);
        }
    }

    bool AP_Character::TeleportToPlayer(Player* target)
    {
        if (!player->TeleportTo(target->GetMapId(), target->GetPositionX(), target->GetPositionY(), target->GetPositionZ(), target->GetOrientation()))
        {
            return false;
        }

        player->CastSpell(player, TELEPORT_SPELL_ID, true);
        return true;
    }

    uint32 AP_Character::GetShopTierPrice(uint8 level) const
    {
        return static_cast<uint32>(uint64(AP_StoneShop::GetTierPrice(level, GetGoalLevel())) * shopPriceMultiplier / 100);
    }

    uint32 AP_Character::GetGoldPouchAmount() const
    {
        if (!player)
        {
            return 0;
        }

        // One Stone Shop item at the character's level, in a shop of three per tier, so the shop's
        // multiplier scales it as well as its own.
        return static_cast<uint32>(uint64(GetShopTierPrice(player->GetLevel())) * goldPouchMultiplier / 100);
    }

    void AP_Character::SendLevelReport() const
    {
        ChatHandler chat(player->GetSession());

        // maxLevel arrives with the slot data. Until it does, OnPlayerGiveXP treats the character
        // as capped and banks nothing, so saying nothing about it would be misleading.
        if (maxLevel == 0)
        {
            chat.SendSysMessage(fmt::format("Archipelago level |cFF4CFF00{}|r", apLevel));
            chat.SendSysMessage("|cFFFFF380Waiting for slot data from the Archipelago server - experience is not being counted yet.");
            return;
        }

        if (apLevel >= maxLevel)
        {
            chat.SendSysMessage(fmt::format("Archipelago level |cFF4CFF00{}|r of |cFF4CFF00{}|r - level cap reached.", apLevel, maxLevel));
            return;
        }

        chat.SendSysMessage(fmt::format("Archipelago level |cFF4CFF00{}|r of |cFF4CFF00{}|r", apLevel, maxLevel));

        if (progressiveLevelCap)
        {
            if (apLevel >= GetLevelCap())
            {
                chat.SendSysMessage(fmt::format("Level cap |cFF4CFF00{}|r reached - the next Progressive Level Cap lets you earn another level.", GetLevelCap()));
                return;
            }

            chat.SendSysMessage(fmt::format("Level cap: |cFF4CFF00{}|r", GetLevelCap()));
        }

        // The XP table stops at the realm's level cap, so do not divide blindly.
        if (xpForLevel == 0)
        {
            chat.SendSysMessage(fmt::format("Experience: |cFF4CFF00{}|r |cFF808080(no requirement on record for this level)|r", apExp));
            return;
        }

        double progress = 100.0 * static_cast<double>(apExp) / static_cast<double>(xpForLevel);
        uint32 remaining = xpForLevel > apExp ? xpForLevel - apExp : 0;

        chat.SendSysMessage(fmt::format("Experience: |cFF4CFF00{}|r / |cFF4CFF00{}|r |cFF5F5FD7({:.1f}%)|r", apExp, xpForLevel, progress));
        chat.SendSysMessage(fmt::format("|cFF4CFF00{}|r experience to level |cFF4CFF00{}|r", remaining, apLevel + 1));
    }

    void AP_Character::SendExperienceBar() const
    {
        // The real experience fields never move, so the client is shown the Archipelago bar
        // through a hand-built values update the server-side player object never sees.
        UpdateMask mask;
        mask.SetCount(player->GetValuesCount());
        mask.SetBit(PLAYER_XP);
        mask.SetBit(PLAYER_NEXT_LEVEL_XP);

        bool capped = maxLevel > 0 && apLevel >= maxLevel;

        ByteBuffer block;
        block << uint8(UPDATETYPE_VALUES);
        block << player->GetPackGUID();
        block << uint8(mask.GetBlockCount());
        mask.AppendToPacket(&block);
        block << uint32(capped ? xpForLevel : apExp);
        block << uint32(xpForLevel);

        UpdateData data;
        data.AddUpdateBlock(block);

        WorldPacket packet;
        data.BuildPacket(packet);
        player->SendDirectMessage(&packet);
    }

    bool AP_Character::IsSlotConnected() const
    {
        return ap && ap->GetState() >= Network::Client::State::SlotConnected;
    }

    bool AP_Character::IsLocationChecked(int32 locationId) const
    {
        // The server's list also covers the checks made elsewhere, such as by a !collect.
        return checkedLocations.contains(locationId) || (IsSlotConnected() && !ap->GetMissingLocations().contains(locationId));
    }

    void AP_Character::HintLocations(std::vector<int64> locationIds)
    {
        std::erase_if(locationIds, [&](int64 locationId) { return hintedLocations.contains(locationId); });
        if (locationIds.empty() || !IsSlotConnected())
        {
            return;
        }

        // Ahead of the server's update, which a scroll read or the shop opened straight after could beat.
        hintedLocations.insert(locationIds.begin(), locationIds.end());
        ap->LocationScouts({ locationIds.begin(), locationIds.end() }, CREATE_AS_HINT_ANNOUNCE_NEW);
    }

    void AP_Character::SayToArchipelago(const std::string& text)
    {
        if (!run)
        {
            return;
        }

        if (!IsSlotConnected())
        {
            ChatHandler(player->GetSession()).SendSysMessage("|cFFFF0000Not connected to the Archipelago server, the message was not sent.");
            return;
        }

        // Deliberately not remembered as a pending echo: the text never went through the chat
        // box, so the room's echo of it is the only confirmation the player gets.
        ap->Say(text);
    }

    void AP_Character::OnPlayerAchievementComplete(const AchievementEntry* achievement)
    {
        if (!achievement)
        {
            return;
        }

        auto checkId = locations.achievements.GetLocationId(achievement);
        if (checkId.has_value())
        {
            CheckLocation(checkId.value());
        }

        if (achievement->ID == goalAchievementId)
        {
            CompleteGoal();
        }
    }

    void AP_Character::OnPlayerCriteriaProgress(const AchievementCriteriaEntry* criteria)
    {
        if (!criteria)
        {
            return;
        }

        auto checkId = locations.explorations.GetLocationId(criteria->ID);
        if (checkId.has_value())
        {
            CheckLocation(checkId.value());
        }
    }

    void AP_Character::OnPlayerDied(const std::string& cause)
    {
        if (!ap || !deathLinkEnabled)
        {
            return;
        }

        double timestamp = ap->GetServerTime();
        if (lastDeathTime > 0.0 && timestamp - 3.0 < lastDeathTime)
        {
            // Prevent from sending a death link if we just died from one
            return;
        }

        nlohmann::json data
        {
            { "cause", cause },
            { "source", slot },
            { "time", timestamp },
        };
        lastDeathTime = timestamp;
        ap->Bounce(data, {}, {}, { "DeathLink" });
    }

    void AP_Character::OnPlayerCompleteQuest(const Quest* quest)
    {
        if (!quest)
        {
            return;
        }

        auto checkId = locations.quests.GetLocationId(quest);
        if (checkId.has_value())
        {
            CheckLocation(checkId.value());
        }

        SendRewardedQuests();
    }

    void AP_Character::SendRewardedQuests()
    {
        // The launcher's tracker hides the prerequisites done, which aren't locations it'd see checked.
        // Sent whole each time: it's a few thousand ids at most, and a dropped one is fixed by the next.
        const RewardedQuestSet& rewarded = player->getRewardedQuests();
        ap->Set(ap->GetPlayerNumber(), "quests", std::vector<uint32>(rewarded.begin(), rewarded.end()));
    }

    void AP_Character::OnPlayerGiveXP(uint32& xp, Unit* victim, uint8 xpSource)
    {
        // KillRewarder pays the hunter pet out of whatever is left of xp once this hook returns,
        // and the character's experience is diverted into the hidden Archipelago bar below. Give
        // the pet its XP first, or it never earns a level of its own.
        GivePetXP(xp, xpSource);

        if (IsExperienceCapped())
        {
            xp = 0;
            return;
        }

        // The character's own experience bar never moves -- xp is zeroed below -- so the
        // Progressive Experience Rate bonus has to be applied here, to the hidden Archipelago
        // experience that drives apLevel and the level location checks.
        uint32 xpBonusPct = GetProgressiveStep(Items::ProgressiveType::ExperienceRate);
        if (xpBonusPct > 0)
        {
            uint64 boosted = static_cast<uint64>(xp) * (100 + xpBonusPct) / 100;
            xp = static_cast<uint32>(std::min<uint64>(boosted, std::numeric_limits<uint32>::max()));
        }

        GiveArchipelagoExperience(xp, victim);
        xp = 0;
    }

    void AP_Character::OnPlayerBeforeGetLevelForXPGain(uint8& level)
    {
        level = apLevel;
    }

    void AP_Character::OnPlayerLevelChanged()
    {
        // GiveLevel rewrote PLAYER_NEXT_LEVEL_XP; the core batches it into the next map update,
        // which precedes the world update that flushes the flag, so a send from here would lose.
        experienceBarStale = true;

        if (IsSlotConnected())
        {
            ap->Set(ap->GetPlayerNumber(), "level", player->GetLevel());
        }
    }

    void AP_Character::OnPlayerSendInitialPacketsBeforeAddToMap()
    {
        // Fires right before a fresh create block with the real fields: a far teleport, or a client
        // reconnecting to a character still in world. A first login has no character yet.
        experienceBarStale = true;
    }

    void AP_Character::OnPlayerLearnTaxiNode(uint32 nodeId)
    {
        auto checkId = locations.flightPaths.GetLocationId(nodeId);
        if (checkId.has_value())
        {
            CheckLocation(checkId.value());
        }
    }

    void AP_Character::OnPlayerTextEmote(uint32 textEmote, ObjectGuid target)
    {
        if ((textEmote != TEXT_EMOTE_HELLO && textEmote != TEXT_EMOTE_SALUTE) || !target.IsCreature())
        {
            return;
        }

        auto checkId = locations.leaders.GetLocationId(target.GetEntry());
        if (checkId.has_value() && !checkedLocations.contains(checkId.value()))
        {
            CheckLocation(checkId.value());
        }
    }

    void AP_Character::OnDungeonEncounterCredited(uint32 encounterId)
    {
        auto checkId = locations.bosses.GetLocationId(encounterId);
        if (checkId.has_value() && !checkedLocations.contains(checkId.value()))
        {
            CheckLocation(checkId.value());
        }
    }

    void AP_Character::OnInitializeLockedDungeons(uint32& lockData, const lfg::LFGDungeonData* dungeon) const
    {
        // A reason the core already found, such as the character's level, is the one shown
        if (lockData || !IsDungeonLocked(dungeon->map))
        {
            return;
        }

        // The client's closest lock reason, as the zone item is what the character is missing
        lockData = lfg::LFG_LOCKSTATUS_MISSING_ITEM;
    }

    bool AP_Character::OnPlayerCanLearnSpell(uint32 spellId)
    {
        // A randomized spell is the multiworld's to hand over, so every other way of picking it up
        // -- a trainer, a quest reward, a spell that teaches another -- comes away empty.
        return spellId == grantingSpell || !items.spells.IsRandomized(spellId);
    }

    void AP_Character::OnPlayerGetTrainerSpellState(uint32 spellId, Trainer::SpellState& state)
    {
        Optional<int> locationId = locations.spells.GetLocationId(spellId);
        if (!locationId.has_value())
        {
            return;
        }

        if (checkedLocations.contains(locationId.value()))
        {
            // The check has been sent, so there is nothing left here to buy -- including for a
            // character still waiting on the spell itself to come back from the multiworld.
            state = Trainer::SpellState::Known;
            return;
        }

        if (state != Trainer::SpellState::Known)
        {
            // Whatever the trainer worked out stands: the check is bought the ordinary way.
            return;
        }

        // The multiworld handed the spell over before its check was bought, and the trainer will
        // not sell what a character already knows. The level requirement is all that is left of
        // the trainer's own answer, so it is applied here and the entry goes back on offer.
        Optional<Items::SpellItem> spell = items.spells.GetSpellBySpellId(spellId);
        uint8 reqLevel = spell.has_value() ? spell.value().reqLevel : 0;
        state = player->GetLevel() >= reqLevel
            ? Trainer::SpellState::Available
            : Trainer::SpellState::Unavailable;
    }

    void AP_Character::OnPlayerBeforeReceiveSpellListFromTrainer(WorldPackets::NPC::TrainerList& trainerList)
    {
        // A spent row is dropped from the list rather than sent as known, because a row the client
        // has ever seen is one it can bring back: it redraws an open trainer window from its own
        // spellbook, and a check never adds to that, so every spent row turns green again the next
        // time anything at all is learned -- an Archipelago item landing is enough. A row that was
        // never in the packet has nothing to redraw from.
        std::erase_if(trainerList.Spells, [this](const WorldPackets::NPC::TrainerListSpell& spell)
        {
            Optional<int> locationId = locations.spells.GetLocationId(spell.SpellID);
            return locationId.has_value() && checkedLocations.contains(locationId.value());
        });
    }

    void AP_Character::OnPlayerAfterTrainSpell(Creature* trainer, uint32 spellId)
    {
        Optional<int> locationId = locations.spells.GetLocationId(spellId);
        if (!locationId.has_value() || checkedLocations.contains(locationId.value()))
        {
            return;
        }

        CheckLocation(locationId.value());
        ReopenTrainerWindow(trainer);
    }

    void AP_Character::OnPlayerUpdateSkill(uint32 skillId, uint32 newValue)
    {
        // Every value reached, not just this one: a skill can be set past some of its checks without rising
        // through them, as Fist Weapons is when learned, starting at the Unarmed value.
        std::list<int64> reached;
        for (int locationId : locations.skills.GetLocationIds(skillId, newValue))
        {
            if (!checkedLocations.contains(locationId))
            {
                reached.push_back(locationId);
            }
        }

        CheckLocations(reached);
    }

    void AP_Character::ReopenTrainerWindow(Creature* trainer)
    {
        if (!trainer || !player)
        {
            return;
        }

        // A check teaches nothing, and the client works an open trainer window out from its own
        // spellbook: the row just bought stays on offer, and it throws away any spell list the
        // server sends it uninvited. The one list it does honour is the one it asked for itself,
        // so the trainer is handed back the way talking to it does -- except that the menu is cut
        // down to the training option alone. A single-option menu is auto-selected by the client,
        // which turns into the request that gets the window redrawn; leaving the other options on
        // it (talent unlearning, from level 10) would stop at the menu and cost a manual click.
        //
        // The quests are left out for the same reason. Most class and mount trainers are quest
        // givers as well, and SendGossipMenu writes whatever the quest menu holds into the same
        // packet -- so a trainer with a quest to offer would arrive as more than one entry and stop
        // at the menu again. Nothing here wants them: the menu is thrown away either way.
        player->PrepareGossipMenu(trainer, trainer->GetGossipMenuId(), false);

        GossipMenu& menu = player->PlayerTalkClass->GetGossipMenu();

        // The menu is keyed by option id rather than laid out as a run of indices, and the ids come
        // from the database, so the option is looked for over what the menu actually holds.
        const GossipMenuItem* trainingOption = nullptr;
        const GossipMenuItemData* trainingData = nullptr;
        for (const auto& [itemId, item] : menu.GetMenuItems())
        {
            if (item.OptionType == GOSSIP_OPTION_TRAINER)
            {
                trainingOption = &item;
                trainingData = menu.GetItemData(itemId);
                break;
            }
        }

        if (!trainingOption)
        {
            // Nothing to cut the menu down to, so hand over whatever the creature would have shown
            player->SendPreparedGossip(trainer);
            return;
        }

        // Copied out before the menu is emptied, which invalidates both pointers
        uint8 icon = trainingOption->MenuItemIcon;
        std::string message = trainingOption->Message;
        uint32 sender = trainingOption->Sender;
        uint32 actionMenuId = trainingData ? trainingData->GossipActionMenuId : 0;
        uint32 actionPoi = trainingData ? trainingData->GossipActionPoi : 0;

        uint32 textId = player->GetGossipTextId(trainer);
        if (uint32 menuId = menu.GetMenuId())
        {
            textId = player->GetGossipTextId(menuId, trainer);
        }

        // The data goes back alongside the option: Player::OnGossipSelect drops any selection whose
        // item has none, which would leave the client waiting on a reply that never comes and the
        // creature unable to be talked to again until it is out of range.
        constexpr uint32 onlyItemId = 0;
        menu.ClearMenu();
        menu.AddMenuItem(onlyItemId, icon, message, sender, GOSSIP_OPTION_TRAINER, "", 0);
        menu.AddGossipMenuItemData(onlyItemId, actionMenuId, actionPoi);
        player->PlayerTalkClass->SendGossipMenu(textId, trainer->GetGUID());
    }

    void AP_Character::OnPlayerAfterTakeItemFromMail(uint32 wowItemId)
    {
        // Collecting a tier from the mailbox is the moment a character can end up holding two rungs
        // of the same ladder, and it is the only moment outside an item sync that it happens. Every
        // other mail -- gear, a gold pouch -- leaves nothing to tidy up, so it costs a lookup here
        // rather than a bag sweep.
        for (Items::ProgressiveType type : { Items::ProgressiveType::Food, Items::ProgressiveType::Drink })
        {
            const Items::ProgressiveItem* progressive = items.progressive.GetProgressiveItemByType(type);
            if (!progressive)
            {
                continue;
            }

            const std::vector<uint32>& steps = progressive->steps;
            if (std::find(steps.begin(), steps.end(), wowItemId) != steps.end())
            {
                RemoveOutgrownProgressiveItems(type);
                return;
            }
        }
    }

    void AP_Character::OnPlayerCreateItem(Item* item)
    {
        apStone.OnPlayerCreateItem(item);
    }

    void AP_Character::OnPlayerBeforeLogout()
    {
        SaveToDatabase();
    }

    bool AP_Character::OnPlayerChat(uint32 type, const std::string& msg, const std::string& channelName)
    {
        if (msg.empty() || !run)
        {
            return true;
        }

        bool relayedChannel = type == CHAT_MSG_CHANNEL && sConfig.IsChatChannelRelayed(channelName);
        if (type != CHAT_MSG_SAY && !relayedChannel)
        {
            return true;
        }

        const std::string& prefix = sConfig.GetChatCommandPrefix();
        if (!prefix.empty() && msg.size() > prefix.size() && msg.compare(0, prefix.size(), prefix) == 0)
        {
            SendCommandToArchipelago(msg.substr(prefix.size()));

            // Kept out of the game world: the room echoes the command back to every slot, so
            // letting it through as well would say the same thing twice.
            return false;
        }

        if (relayedChannel || sConfig.IsSayRelayed())
        {
            RelayChatToArchipelago(msg);
        }

        return true;
    }

    void AP_Character::OnPlayerSpellCast(const Spell* spell)
    {
        // The use was cleared by CanUseConsumable a moment ago, and casting is what uses the item up.
        if (spell->m_CastItem->GetEntry() == SCROLL_OF_DIVINATION_ITEM_ID && IsSlotConnected())
        {
            std::vector<int64> locations = GetUnhintedLocations();
            Acore::Containers::RandomResize(locations, scrollOfDivinationHints);
            HintLocations(std::move(locations));
        }
        else if (spell->m_CastItem->GetEntry() == TOME_OF_INSIGHT_ITEM_ID && !IsExperienceCapped())
        {
            uint64 experience = uint64(xpForLevel) * tomeOfInsightExperience / 100;
            GiveArchipelagoExperience(std::max<uint32>(static_cast<uint32>(experience), 1), nullptr);
        }
        else if (spell->m_CastItem->GetEntry() == SOULSTONE_ITEM_ID)
        {
            ApplySoulstone(GetSoulstoneTarget());
        }
    }

    void AP_Character::OnUseArchipelagoStone(Item* item)
    {
        if (!item)
        {
            return;
        }

        apStone.OnUse(item);
    }

    void AP_Character::OnSelectArchipelagoStoneGossip(Item* item, uint32 sender, uint32 action)
    {
        if (!item)
        {
            return;
        }

        apStone.OnGossipSelect(item, sender, action);
    }

    bool AP_Character::CanUseConsumable(uint32 itemId)
    {
        ChatHandler chat(player->GetSession());

        if (itemId == SCROLL_OF_DIVINATION_ITEM_ID)
        {
            if (!IsSlotConnected())
            {
                chat.SendSysMessage("|cFFFF0000The scroll stays blank until the slot is connected.");
                return false;
            }

            if (GetUnhintedLocations().empty())
            {
                chat.SendSysMessage("|cFFFF0000Every location left in your world is already hinted.");
                return false;
            }
        }
        else if (itemId == TOME_OF_INSIGHT_ITEM_ID)
        {
            // maxLevel arrives with the slot data.
            if (maxLevel == 0)
            {
                chat.SendSysMessage("|cFFFF0000The tome stays blank until the slot is connected.");
                return false;
            }

            if (apLevel >= maxLevel || xpForLevel == 0)
            {
                chat.SendSysMessage("|cFFFF0000You have reached the Archipelago level cap, the tome has nothing left to teach you.");
                return false;
            }

            if (IsExperienceCapped())
            {
                chat.SendSysMessage("|cFFFF0000You have reached your level cap, the tome has nothing to teach you until your next Progressive Level Cap.");
                return false;
            }
        }
        else if (itemId == SOULSTONE_ITEM_ID)
        {
            // The checks Soulstone Resurrection makes on its target, which the item's spell does not.
            Player* target = GetSoulstoneTarget();
            if (target != player)
            {
                if (!player->IsInSameRaidWith(target))
                {
                    chat.SendSysMessage("|cFFFF0000Your target is not in your group.");
                    return false;
                }

                if (!target->IsAlive())
                {
                    chat.SendSysMessage("|cFFFF0000Your target is dead.");
                    return false;
                }

                if (!player->IsWithinDistInMap(target, SOULSTONE_RANGE) || !player->IsWithinLOSInMap(target))
                {
                    chat.SendSysMessage("|cFFFF0000Your target is out of range.");
                    return false;
                }
            }
        }

        return true;
    }

#ifdef MOD_ARCHIPELAWOW_TRANSMOG
    void AP_Character::OnSelectArchipelagoStoneGossipCode(uint32 sender, uint32 action, const char* code)
    {
        apStone.OnGossipSelectCode(sender, action, code);
    }

    bool AP_Character::CanPacketSend(const WorldPacket& packet)
    {
        return apStone.CanPacketSend(packet);
    }
#endif

    bool AP_Character::CanPacketReceive(const WorldPacket& packet)
    {
        switch (packet.GetOpcode())
        {
            case CMSG_ACTIVATETAXI:
            case CMSG_ACTIVATETAXIEXPRESS:
                return CanActivateTaxi(packet);
            default:
                return apStone.CanPacketReceive(packet);
        }
    }

    void AP_Character::GrantSpell(uint32 spellId)
    {
        if (!player)
        {
            return;
        }

        // Recorded whether or not the spell has to be taught now, because this is also what tells
        // RemoveUngrantedSpells that the character came by it honestly.
        grantedSpells.insert(spellId);

        Optional<Items::SpellItem> spell = items.spells.GetSpellBySpellId(spellId);
        const std::vector<uint32>& taughtSpells = spell.has_value() ? spell.value().taughtSpells : EMPTY_SPELL_LIST;

        if (taughtSpells.empty())
        {
            LearnGrantedSpell(spellId);
            return;
        }

        // A wrapper is not cast the way the trainer hands it over: the cast runs everything the
        // entry does, and a class mount's also steps the Riding skill, which would leave a bare
        // skill line behind while the riding rank is withheld. What hangs off it is learned one by
        // one instead, less anything the seed registers on its own: a paladin handed Judgement must
        // not come away with Seal of Righteousness too, and a class mount must not carry Apprentice
        // Riding in with it.
        for (uint32 taughtSpell : taughtSpells)
        {
            if (items.spells.HasEntryOfItsOwn(taughtSpell))
            {
                continue;
            }

            grantedSpells.insert(taughtSpell);
            LearnGrantedSpell(taughtSpell);
        }
    }

    void AP_Character::GrantRidingMount(uint32 rankSpellId)
    {
        // Only when the character knows none of the rank's mounts, rather than once per copy: that
        // keeps the replayed item list from teaching another one on every connection, and catches a
        // character up on a rank it received before ranks came with a mount.
        const std::vector<uint32>& mounts = Items::GetRidingRankMounts(rankSpellId, player->getRace(true), player->GetTeamId(true));
        if (mounts.empty() || std::ranges::any_of(mounts, [this](uint32 mountSpellId) { return player->HasSpell(mountSpellId); }))
        {
            return;
        }

        player->learnSpell(Acore::Containers::SelectRandomContainerElement(mounts));
    }

    void AP_Character::LearnGrantedSpell(uint32 spellId)
    {
        if (player->HasSpell(spellId))
        {
            return;
        }

        grantingSpell = spellId;
        player->learnSpell(spellId);
        grantingSpell = 0;
    }

    void AP_Character::RemoveSpellIfUngranted(uint32 spellId)
    {
        if (grantedSpells.contains(spellId) || !player->HasSpell(spellId))
        {
            return;
        }

        player->removeSpell(spellId, SPEC_MASK_ALL, false);
    }

    void AP_Character::RemoveUngrantedSpells()
    {
        if (!player)
        {
            return;
        }

        // A character bound to a slot after it was rolled up keeps whatever it had already learned,
        // and with the starter abilities option on it starts out knowing several of them outright.
        // Anything randomized that the multiworld has not handed over is taken back, higher ranks
        // included -- removeSpell walks the chain -- so the trainer has something left to sell.
        for (auto itr = items.spells.Begin(); itr != items.spells.End(); ++itr)
        {
            uint32 spellId = itr->second.spellId;
            RemoveSpellIfUngranted(spellId);

            // A wrapper lists only what the seed holds back, so all of it goes
            for (uint32 taughtSpell : itr->second.taughtSpells)
            {
                RemoveSpellIfUngranted(taughtSpell);
            }
        }
    }

    void AP_Character::CreateAPClient()
    {
        std::string host = sConfig.GetArchipelagoServerHost();
        std::string port = std::to_string(sConfig.GetArchipelagoServerPort());

        AP_LOG_INFO("Connecting to Archipelago server at {}:{} with UUID {}", host, port, uuid);
        ChatHandler(player->GetSession()).SendSysMessage("Connecting to Archipelago server...");

        ap = std::make_unique<Network::Client>(sArchipelaWoW->GetWebSocketService(), uuid, AP_GAME_NAME, host, port);
        AddArchipelagoClientHandlers();
    }

    void AP_Character::AddArchipelagoClientHandlers()
    {
        if (!ap)
        {
            return;
        }

        ap->SetSlotConnectedHandler([this](const auto& d) { APSlotConnectedHandler(d); });
        ap->SetSocketErrorHandler([this](const auto& e) { APSocketErrorHandler(e); });
        ap->SetSocketDisconnectedHandler([this]() { APSocketDisconnectedHandler(); });
        ap->SetBouncedHandler([this](const auto& p) { APBouncedHandler(p); });
        ap->SetRoomInfoHandler([this]() { APRoomInfoHandler(); });
        ap->SetDataPackageChangedHandler([this](const auto& d) { APDataPackageHandler(d); });
        ap->SetItemsReceivedHandler([this](const auto& i) { APReceivedItemsHandler(i); });
        ap->SetLocationInfoHandler([this](const auto& i) { apStone.OnLocationInfo(i); });
        ap->SetPrintJsonHandler([this](const auto& msg) { APPrintJsonHandler(msg); });
        ap->SetSlotRefusedHandler([this](const auto& e) { APSlotRefusedHandler(e); });
        ap->SetMessageErrorHandler([this](const auto& e) { APMessageErrorHandler(e); });
        ap->SetDataStorageHandler([this](const auto& k, const auto& v) { APDataStorageHandler(k, v); });
    }

    void AP_Character::ConnectAPSlot()
    {
        if (!ap)
        {
            return;
        }

        AP_LOG_INFO("Connecting to Archipelago slot {}...", slot);
        ChatHandler(player->GetSession()).SendSysMessage(fmt::format("Connecting to Archipelago slot |cFFFF00FF{}|r...", slot));

        std::string password = sConfig.GetArchipelagoPassword();
        ap->ConnectSlot(slot, password, 0b111, tags);
    }

    AP_Character* AP_Character::LoadFromDatabase(Player* player)
    {
        if (!player)
        {
            return nullptr;
        }

        Database::AP_DatabasePreparedStatement* stmt = Database::ArchipelaWoWDatabase.GetPreparedStatement(Database::AP_SEL_CHARACTER);
        stmt->SetData(0, player->GetGUID().GetCounter());
        PreparedQueryResult result = Database::ArchipelaWoWDatabase.Query(stmt);
        if (!result)
        {
            return nullptr;
        }

        std::string uuid = (*result)[0].Get<std::string>();
        std::string slot = (*result)[1].Get<std::string>();
        int itemIndex = (*result)[2].Get<int>();
        uint8 level = (*result)[3].Get<uint8>();
        uint32 xp = (*result)[4].Get<uint32>();
        bool goal = (*result)[5].Get<bool>();
        return new AP_Character(player, uuid, slot, itemIndex, level, xp, goal);
    }

    Optional<AP_Character::SlotBinding> AP_Character::GetSlotBinding(const std::string& slot)
    {
        Database::AP_DatabasePreparedStatement* stmt = Database::ArchipelaWoWDatabase.GetPreparedStatement(Database::AP_SEL_CHARACTER_BY_SLOT);
        stmt->SetData(0, slot);
        PreparedQueryResult result = Database::ArchipelaWoWDatabase.Query(stmt);
        if (!result)
        {
            return std::nullopt;
        }

        return SlotBinding{ (*result)[0].Get<ObjectGuid::LowType>(), (*result)[1].Get<bool>() };
    }

    void AP_Character::SaveToDatabase()
    {
        if (!player)
        {
            return;
        }

        Database::AP_DatabasePreparedStatement* stmt = Database::ArchipelaWoWDatabase.GetPreparedStatement(Database::AP_REP_CHARACTER);
        stmt->SetArguments(player->GetGUID().GetCounter(), uuid, slot, itemIndex, apLevel, apExp, goalCompleted);
        Database::ArchipelaWoWDatabase.Execute(stmt);

        nextSave = GameTime::GetGameTime() + std::chrono::seconds(15);
    }

    void AP_Character::LoadPreferences()
    {
        Database::AP_DatabasePreparedStatement* stmt = Database::ArchipelaWoWDatabase.GetPreparedStatement(Database::AP_SEL_PREFERENCES);
        stmt->SetData(0, player->GetGUID().GetCounter());
        PreparedQueryResult result = Database::ArchipelaWoWDatabase.Query(stmt);
        if (!result)
        {
            return;
        }

        casterHeirlooms = (*result)[0].Get<bool>();
        allArmorTypes = (*result)[1].Get<bool>();
        for (uint8 slot = 0; slot < Items::MAX_HEIRLOOM_WEAPON_SLOTS; ++slot)
        {
            heirloomWeapons[slot] = (*result)[2 + slot].Get<uint32>();
        }
        heirloomWeaponsSent = (*result)[5].Get<uint8>();
        casterWorldBuffs = (*result)[6].Get<bool>();
        pendingWorldBuffs = (*result)[7].Get<uint8>();
        casterWeapons = (*result)[8].Get<bool>();

        std::istringstream traps((*result)[9].Get<std::string>());
        std::string trap;
        while (std::getline(traps, trap, ','))
        {
            Optional<Items::TrapType> type = Items::TrapTypeFromValue(static_cast<uint32>(std::stoul(trap)));
            if (type)
            {
                pendingTraps.push_back(type.value());
            }
        }
    }

    void AP_Character::SavePreferences()
    {
        std::string traps;
        for (Items::TrapType type : pendingTraps)
        {
            traps += fmt::format("{}{}", traps.empty() ? "" : ",", static_cast<uint32>(type));
        }

        Database::AP_DatabasePreparedStatement* stmt = Database::ArchipelaWoWDatabase.GetPreparedStatement(Database::AP_REP_PREFERENCES);
        stmt->SetArguments(player->GetGUID().GetCounter(), casterHeirlooms, allArmorTypes,
            heirloomWeapons[0], heirloomWeapons[1], heirloomWeapons[2], heirloomWeaponsSent, casterWorldBuffs, pendingWorldBuffs,
            casterWeapons, traps);
        Database::ArchipelaWoWDatabase.Execute(stmt);
    }

    void AP_Character::SendPendingHeirloomWeapons()
    {
        // In slot order, stopping at the first empty slot: a weapon whose slot is still empty waits
        // in the stone for the player to pick it, and the ones after it wait behind it.
        uint8 sentBefore = heirloomWeaponsSent;
        while (GetPendingHeirloomWeapons() > 0)
        {
            uint32 weapon = GetHeirloomWeapon(heirloomWeaponsSent);
            if (!weapon)
            {
                break;
            }

            // From whoever sent the copy for this slot, even when the player fills it much later
            MailItemReward(weapon, items.heirlooms.weapon, heirloomWeaponSenders[heirloomWeaponsSent]);
            ++heirloomWeaponsSent;
        }

        if (heirloomWeaponsSent != sentBefore)
        {
            SavePreferences();
        }
    }

    void AP_Character::SyncLocationChecks()
    {
        if (!player || !ap)
        {
            return;
        }

        Database::AP_DatabasePreparedStatement* stmt = Database::ArchipelaWoWDatabase.GetPreparedStatement(Database::AP_SEL_LOCATION_CHECKS);
        stmt->SetData(0, player->GetGUID().GetCounter());
        PreparedQueryResult result = Database::ArchipelaWoWDatabase.Query(stmt);
        if (result)
        {
            std::list<int64> locationChecks;
            do
            {
                Field* fields = result->Fetch();
                int32 locationId = fields[0].Get<int32>();
                locationChecks.push_back(locationId);
                checkedLocations.insert(locationId);
            } while (result->NextRow());

            ap->LocationChecks(locationChecks);
        }

        if (goalCompleted)
        {
            ap->StatusUpdate(Network::Client::ClientStatus::Goal);
        }
    }

    void AP_Character::CatchUpMissedProgress()
    {
        // Has the core credit what it skipped, such as the areas explored in GM mode: the hooks check those
        // as they're credited. They don't fire again for what was credited before, which the loops below cover.
        player->CheckAllAchievementCriteria();

        // What was done with no slot data to tell which are locations, and which achievement is the goal:
        // before the slot was first connected, such as a new character's starting area, discovered on its
        // first login, or during a login it never connected in.
        std::list<int64> missed;
        for (const auto& [achievementId, locationId] : locations.achievements.GetLocations())
        {
            if (!checkedLocations.contains(locationId) && player->HasAchieved(achievementId))
            {
                missed.push_back(locationId);
            }
        }

        AchievementMgr* achievementMgr = player->GetAchievementMgr();
        for (const auto& [criteriaId, locationId] : locations.explorations.GetLocations())
        {
            const AchievementCriteriaEntry* criteria = sAchievementCriteriaStore.LookupEntry(criteriaId);
            if (!criteria || checkedLocations.contains(locationId))
            {
                continue;
            }

            // Completing the achievement resets its criteria's progress
            CriteriaProgress* progress = achievementMgr->GetCriteriaProgress(criteria);
            if (player->HasAchieved(criteria->referredAchievement) || (progress && progress->counter > 0))
            {
                missed.push_back(locationId);
            }
        }

        for (const auto& [nodeId, locationId] : locations.flightPaths.GetLocations())
        {
            if (!checkedLocations.contains(locationId) && player->m_taxi.IsTaximaskNodeKnown(nodeId))
            {
                missed.push_back(locationId);
            }
        }

        for (const auto& [questId, locationId] : locations.quests.GetLocations())
        {
            if (!checkedLocations.contains(locationId) && player->IsQuestRewarded(questId))
            {
                missed.push_back(locationId);
            }
        }

        for (const auto& [skillId, values] : locations.skills.GetLocations())
        {
            for (int locationId : locations.skills.GetLocationIds(skillId, player->GetPureSkillValue(skillId)))
            {
                if (!checkedLocations.contains(locationId))
                {
                    missed.push_back(locationId);
                }
            }
        }

        CheckLocations(missed);

        if (!goalCompleted && player->HasAchieved(goalAchievementId))
        {
            CompleteGoal();
        }
    }

    void AP_Character::CompleteGoal()
    {
        goalCompleted = true;
        SaveToDatabase();
        if (ap)
        {
            ap->StatusUpdate(Network::Client::ClientStatus::Goal);
        }
    }

    void AP_Character::RewardItem(int64_t itemId, bool alreadyRewarded, bool alreadyCounted, int sender)
    {
        auto item = items.items.GetWoWItemId(itemId);
        if (item.has_value())
        {
            // Recorded on every pass, as the item list is replayed on each connection: the stone
            // offers a glyph long after its item was used up.
            const ItemTemplate* itemTemplate = sObjectMgr->GetItemTemplate(item.value());
            if (itemTemplate && itemTemplate->Class == ITEM_CLASS_GLYPH)
            {
                receivedGlyphs.insert(item.value());
            }

            if (!alreadyRewarded)
            {
                MailItemReward(item.value(), itemId, sender);
            }
            return;
        }

        if (const Items::HeirloomPiece* piece = items.heirlooms.GetPiece(itemId))
        {
            if (!alreadyRewarded)
            {
                MailItemReward(PrefersCasterHeirlooms() ? piece->caster : piece->melee, itemId, sender);
            }
            return;
        }

        if (itemId == items.heirlooms.weapon)
        {
            // Counted again on every connection, like a progressive item: the count is not saved, and
            // it is what says which slot each copy fills. The waiting weapons go out on every pass,
            // so a slot the player filled while the item list was still replaying is sent here, and
            // one already sent never is again.
            if (!alreadyCounted)
            {
                heirloomWeaponSenders.push_back(sender);
            }

            SendPendingHeirloomWeapons();

            if (!alreadyRewarded && GetPendingHeirloomWeapons() > 0)
            {
                ChatHandler(player->GetSession()).SendSysMessage(
                    "|cFFFFF380You received an Heirloom Weapon! Choose it in the Archipelago Stone's Preferences.");
            }
            return;
        }

        if (itemId == items.worldBuffs.apItemId)
        {
            if (!alreadyRewarded)
            {
                ApplyWorldBuff();
            }
            return;
        }

        if (Optional<Items::TrapType> trap = items.traps.GetTrap(itemId))
        {
            if (!alreadyRewarded)
            {
                ReceiveTrap(trap.value());
            }
            return;
        }

        auto gear = items.gear.GetGearItem(itemId);
        if (gear.has_value())
        {
            if (!alreadyRewarded)
            {
                // Rolled here rather than upstream when the seed was built. Which piece fits depends
                // on the level the character is at when the item lands and on what its class can
                // wear, and the multiworld knows neither when it generates.
                Optional<uint32> rolled = sArchipelaWoW->GetGearPool().Roll(
                    gear.value().category, gear.value().quality, player,
                    gearRewardLevelWindow, PrefersAllArmorTypes(), WantsHeldOffHands(), maxLevel
                );
                if (!rolled)
                {
                    AP_LOG_ERROR("No gear candidate for Archipelago item {} (category {}, quality {}) for a level {} class {}!",
                        itemId, static_cast<uint32>(gear.value().category), gear.value().quality,
                        player->GetLevel(), static_cast<uint32>(player->getClass()));
                    return;
                }

                MailItemReward(rolled.value(), itemId, sender);
            }
            return;
        }

        auto zone = items.zones.GetZone(itemId);
        if (zone.has_value())
        {
            unlockedZones.insert(zone.value().id);

            for (uint32 itemId : zone.value().keys)
            {
                if (!player->HasItemCount(itemId, 1))
                {
                    player->AddItem(itemId, 1);
                }
            }

            return;
        }

        auto spell = items.spells.GetSpellByItemId(itemId);
        if (spell.has_value())
        {
            // Granted on every pass rather than only the first: unlike a mailed reward, a spell can
            // go missing from a character -- a spec reset, a hand-edited database -- and teaching it
            // again costs nothing when it is already known.
            GrantSpell(spell.value().spellId);
            return;
        }

        auto progressive = items.progressive.GetProgressiveItem(itemId);
        if (progressive.has_value())
        {
            const Items::ProgressiveItem& track = progressive.value();

            // Unlike the one-shot rewards above, a progressive track is worth the sum of every copy
            // the slot has ever received, so the copies handed out in earlier sessions have to be
            // counted again after a relog. `alreadyCounted` only keeps the same copy from being
            // counted twice when the server replays the item list.
            uint32& count = progressiveCounts[track.type];
            if (!alreadyCounted)
            {
                ++count;
            }

            if (track.type == Items::ProgressiveType::Riding)
            {
                // Every rank up to the count rather than only the newest, and on every pass rather
                // than only on a fresh copy: the item list is replayed on each connection, and the
                // ranks a character already learned have to be recorded again or the sweep below
                // would take them back off it.
                for (uint32 rank = 0; rank < count && rank < track.steps.size(); ++rank)
                {
                    GrantSpell(track.steps[rank]);
                    GrantRidingMount(track.steps[rank]);
                }

                return;
            }

            // The food and drink tracks pay out a real item per copy rather than a percentage
            bool grantsItem = track.type == Items::ProgressiveType::Food || track.type == Items::ProgressiveType::Drink;
            if (grantsItem && !alreadyRewarded && count > 0 && count <= track.steps.size())
            {
                MailItemReward(track.steps[count - 1], itemId, sender);
            }

            return;
        }

        if (itemId == items.levels)
        {
            if (progressiveLevelCap)
            {
                if (!alreadyCounted)
                {
                    ++levelCapItems;
                }

                if (!alreadyRewarded)
                {
                    ChatHandler(player->GetSession()).SendSysMessage(fmt::format("Your level cap is now |cFF4CFF00{}|r.", GetLevelCap()));
                }
                return;
            }

            if (!alreadyRewarded)
            {
                player->GiveLevel(player->GetLevel() + 1);
            }
            return;
        }

        if (itemId == items.friendTeleport)
        {
            friendTeleportUnlocked = true;
            return;
        }

        if (itemId == items.goldPouch)
        {
            if (!alreadyRewarded)
            {
                MailSender mailSender = GetMailSender(sender);
                CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
                MailDraft("Gold Pouch", "")
                    .AddMoney(GetGoldPouchAmount())
                    .SendMailTo(trans, MailReceiver(player, player->GetGUID().GetCounter()), mailSender);
                CharacterDatabase.CommitTransaction(trans);
            }
            return;
        }
    }

    void AP_Character::GivePetXP(uint32 xp, uint8 xpSource) const
    {
        // Only a kill should give a pet experience -- not quest, exploration or battleground.
        if (xpSource != PlayerXPSource::XPSOURCE_KILL)
        {
            return;
        }

        Pet* pet = player->GetPet();
        if (!pet)
        {
            return;
        }

        // Mirrors KillRewarder: full kill experience solo, half in a group, before the Progressive
        // Experience Rate bonus -- that bonus buys Archipelago levels. Pet::GivePetXP screens out
        // non-hunter and dead pets and applies the rate config. Its cap is the character's real
        // level, not apLevel: intended, so the pet follows the levels the multiworld hands over.
        pet->GivePetXP(player->GetGroup() ? xp / 2 : xp);
    }

    void AP_Character::GiveArchipelagoExperience(uint32 xp, Unit* victim)
    {
        // The native combat-log line and floating text, which the core skips once OnPlayerGiveXP zeroes
        // the character's own experience.
        if (xp > 0)
        {
            player->SendLogXPGain(xp, victim, 0);
        }

        uint8 levelCap = GetLevelCap();
        apExp += xp;

        while (xpForLevel > 0 && apExp >= xpForLevel && apLevel < levelCap)
        {
            ++apLevel;
            apExp -= xpForLevel;

            // Never down: the character's level is saved apart from apLevel, and may be the one ahead
            if (progressiveLevelCap && player->GetLevel() < apLevel)
            {
                player->GiveLevel(apLevel);
            }

            auto checkId = locations.levels.GetLocationId(apLevel);
            if (checkId.has_value())
            {
                CheckLocation(checkId.value());
            }

            LoadXPForLevel();
        }

        // Experience stops at the start of the cap's level. Callers only get here below the cap, so this is the level it was reached at.
        if (apLevel >= levelCap)
        {
            apExp = 0;

            if (progressiveLevelCap && apLevel < maxLevel)
            {
                ChatHandler(player->GetSession()).SendSysMessage(
                    "|cFFFFF380You have reached your level cap. Receiving a Progressive Level Cap item lets you earn another level.");
            }
        }

        SendExperienceBar();
    }

    bool AP_Character::IsExperienceCapped() const
    {
        // maxLevel is 0 until the slot data arrives, so nothing is counted before then
        return apLevel >= maxLevel || apLevel >= GetLevelCap();
    }

    Player* AP_Character::GetSoulstoneTarget() const
    {
        // The item's spell only targets the character, so the target is its selection instead: a friendly
        // player, or the character itself without one, as a warlock's soulstone falls back to the caster.
        Player* target = player->GetSelectedPlayer();
        return target && target->IsFriendlyTo(player) ? target : player;
    }

    void AP_Character::ApplySoulstone(Player* target)
    {
        // The first rank below level 18, where no rank is created yet.
        uint32 auraSpellId = SOULSTONE_RANKS[0].auraSpellId;
        for (const SoulstoneRank& rank : SOULSTONE_RANKS)
        {
            if (player->GetLevel() >= rank.level)
            {
                auraSpellId = rank.auraSpellId;
            }

            // Only one soul can be stored at a time.
            target->RemoveAurasDueToSpell(rank.auraSpellId);
        }

        player->CastSpell(target, auraSpellId, true);

        // The slot's duration rather than the spell's 15 minutes. The client shows the duration the
        // server sends with the aura, and the target's saved auras keep it across a relog.
        if (Aura* aura = target->GetAura(auraSpellId, player->GetGUID()))
        {
            int32 duration = static_cast<int32>(soulstoneDurationMinutes * MINUTE * IN_MILLISECONDS);
            aura->SetMaxDuration(duration);
            aura->SetDuration(duration);
        }
    }

    void AP_Character::OnPlayerResurrect()
    {
        ApplyPendingWorldBuffs();
    }

    void AP_Character::ApplyWorldBuff()
    {
        // Kept for when the character is back to life, and drawn then rather than now so the ones waiting
        // together don't land on the same buff.
        if (!player->IsAlive())
        {
            ++pendingWorldBuffs;
            SavePreferences();
            ChatHandler(player->GetSession()).SendSysMessage("|cFFFFF380You received a world buff! It will be applied when you come back to life.");
            return;
        }

        const std::vector<uint32>& buffs = PrefersCasterWorldBuffs() ? items.worldBuffs.caster : items.worldBuffs.melee;

        // One the character doesn't have yet, or a refresh once it has them all
        std::vector<uint32> missing;
        std::ranges::copy_if(buffs, std::back_inserter(missing), [this](uint32 spellId) { return !player->HasAura(spellId); });
        const std::vector<uint32>& candidates = missing.empty() ? buffs : missing;
        if (candidates.empty())
        {
            return;
        }

        uint32 spellId = Acore::Containers::SelectRandomContainerElement(candidates);
        const SpellInfo* spellInfo = sSpellMgr->GetSpellInfo(spellId);
        if (!spellInfo)
        {
            AP_LOG_ERROR("Unknown world buff spell {}!", spellId);
            return;
        }

        // Added rather than cast, so the aura lands on this character alone whatever the spell targets.
        if (!player->AddAura(spellId, player))
        {
            ChatHandler(player->GetSession()).SendSysMessage("|cFFFF0000A world buff arrived but could not be applied.");
            return;
        }

        ChatHandler(player->GetSession()).SendSysMessage(fmt::format("|cFFFFF380You received {}!", spellInfo->SpellName[player->GetSession()->GetSessionDbcLocale()]));
    }

    void AP_Character::ApplyPendingWorldBuffs()
    {
        // Until the slot data arrives, there are no buffs to draw from.
        if (pendingWorldBuffs == 0 || !player->IsAlive() || items.worldBuffs.apItemId == 0)
        {
            return;
        }

        uint8 pending = pendingWorldBuffs;
        pendingWorldBuffs = 0;
        for (uint8 i = 0; i < pending; ++i)
        {
            ApplyWorldBuff();
        }
        SavePreferences();
    }

    void AP_Character::ReceiveTrap(Items::TrapType type)
    {
        // Queued even when it can spring, so that a Teleport Trap arriving in the same batch goes
        // first: SpringPendingTraps sees to it on the next update.
        bool canSpring = Traps::CanSpring(player, type);
        pendingTraps.push_back(type);
        if (canSpring)
        {
            return;
        }

        SavePreferences();
        ChatHandler(player->GetSession()).SendSysMessage(
            fmt::format("|cFFFF4040You received a {}! It will spring as soon as it can.", Traps::GetName(type)));
    }

    void AP_Character::SpringTrap(Items::TrapType type)
    {
        std::string name = Traps::GetName(type);
        ChatHandler chat(player->GetSession());

        switch (type)
        {
            case Items::TrapType::Teleport:
            {
                std::vector<const Items::ZoneItem*> zones;
                std::vector<Traps::ZoneMap> zoneMaps;
                for (auto it = items.zones.Begin(); it != items.zones.End(); ++it)
                {
                    const Items::ZoneItem& zone = it->second;
                    const MapEntry* map = sMapStore.LookupEntry(zone.map);
                    if (IsZoneUnlocked(zone.id) && map && !map->Instanceable())
                    {
                        zones.push_back(&zone);
                        zoneMaps.push_back({ zone.id, zone.map });
                    }
                }

                if (Optional<Traps::TeleportSpot> spot = Traps::FindTeleportSpot(player, zoneMaps))
                {
                    player->TeleportTo(spot->mapId, spot->x, spot->y, spot->z, frand(0.0f, 2.0f * float(M_PI)));
                }
                // The stone's own destination in one of the zones, when none of them has a spot to offer
                else if (!zones.empty())
                {
                    const Items::ZoneItem* zone = Acore::Containers::SelectRandomContainerElement(zones);
                    player->TeleportTo(zone->map, zone->x, zone->y, zone->z, zone->o);
                }
                else
                {
                    return;
                }
                player->CastSpell(player, TELEPORT_SPELL_ID, true);
                break;
            }
            case Items::TrapType::Ambush:
                Traps::SpawnAmbush(player);
                break;
            case Items::TrapType::Bombs:
                bombRun = Traps::StartBombRun();
                break;
            case Items::TrapType::Disarm:
                if (Traps::DropWeapons(player) == 0)
                {
                    chat.SendSysMessage(fmt::format("|cFFFF4040You fell into a {}, but nothing slipped out of your hands.", name));
                    return;
                }
                break;
            default:
                if (!Traps::ApplyAura(player, type))
                {
                    AP_LOG_ERROR("Could not apply the {} to {}!", name, player->GetName());
                    return;
                }
                break;
        }

        chat.SendSysMessage(fmt::format("|cFFFF4040You fell into {} {}!", type == Items::TrapType::Ambush ? "an" : "a", name));
    }

    void AP_Character::SpringPendingTraps()
    {
        // The Teleport Trap draws from the slot's zones
        if (pendingTraps.empty() || maxLevel == 0)
        {
            return;
        }

        // Any teleport, a Teleport Trap's or not, holds the traps until the character has stood at
        // its destination for a moment: an aura could fail on the way, and an ambush would spawn
        // where it left.
        std::chrono::milliseconds now = GameTime::GetGameTimeMS();
        if (player->IsBeingTeleported())
        {
            trapsHeldUntil = now + TRAP_DELAY_AFTER_TELEPORT;
            return;
        }
        if (now < trapsHeldUntil)
        {
            return;
        }

        // A Teleport Trap first, so the others spring where it lands
        auto teleport = std::ranges::find(pendingTraps, Items::TrapType::Teleport);
        if (teleport != pendingTraps.end() && Traps::CanSpring(player, Items::TrapType::Teleport))
        {
            pendingTraps.erase(teleport);
            SavePreferences();
            SpringTrap(Items::TrapType::Teleport);
            trapsHeldUntil = now + TRAP_DELAY_AFTER_TELEPORT;
            return;
        }

        std::vector<Items::TrapType> waiting;
        for (Items::TrapType type : pendingTraps)
        {
            // One Bombs Trap at a time
            if (Traps::CanSpring(player, type) && !(type == Items::TrapType::Bombs && bombRun))
            {
                SpringTrap(type);
            }
            else
            {
                waiting.push_back(type);
            }
        }

        if (waiting.size() != pendingTraps.size())
        {
            pendingTraps = std::move(waiting);
            SavePreferences();
        }
    }

    uint32 AP_Character::GetProgressiveStep(Items::ProgressiveType type) const
    {
        auto count = progressiveCounts.find(type);
        if (count == progressiveCounts.end())
        {
            return 0;
        }

        const Items::ProgressiveItem* progressive = items.progressive.GetProgressiveItemByType(type);
        if (!progressive)
        {
            return 0;
        }

        return progressive->ValueAt(count->second);
    }

    void AP_Character::ApplyMovementSpeedBonus()
    {
        if (!player)
        {
            return;
        }

        player->RemoveAurasDueToSpell(MOVEMENT_SPEED_SPELL_ID);

        int32 bonus = static_cast<int32>(GetProgressiveStep(Items::ProgressiveType::MovementSpeed));
        if (bonus <= 0)
        {
            return;
        }

        if (!sSpellMgr->GetSpellInfo(MOVEMENT_SPEED_SPELL_ID))
        {
            AP_LOG_ERROR("Spell {} is missing, so the Progressive Movement Speed bonus cannot be granted. "
                "The module's world database updates have not been applied.", MOVEMENT_SPEED_SPELL_ID);
            return;
        }

        // One aura carrying three effects: on foot, on a ground mount and on a flying mount. All
        // three are of the "always" kind, which the core multiplies into the speed it has already
        // worked out, so the bonus rides on top of mount speed instead of being swallowed by it.
        player->CastCustomSpell(player, MOVEMENT_SPEED_SPELL_ID, &bonus, &bonus, &bonus, true);
    }

    void AP_Character::RemoveOutgrownProgressiveItems(Items::ProgressiveType type)
    {
        if (!player)
        {
            return;
        }

        const Items::ProgressiveItem* progressive = items.progressive.GetProgressiveItemByType(type);
        if (!progressive)
        {
            return;
        }

        // An eternal food or drink is strictly better than every tier below it, and the character
        // cannot bin the old ones itself -- they are ITEM_FLAG_NO_USER_DESTROY -- so left alone
        // they would cost a bag slot per step for the rest of the seed.
        const std::vector<uint32>& steps = progressive->steps;

        // What matters is the best tier the character already holds, not the best one it has been
        // sent: a newer tier may still be sitting in the mail, and taking away the one it is living
        // on until it gets round to collecting would defeat the point of mailing rewards.
        //
        // The bank counts as holding it, on both passes. A character that parks its outgrown tiers
        // there to keep its bags clear still expects them cleared out, and cannot bin them itself:
        // they are ITEM_FLAG_NO_USER_DESTROY, and HandleSellItemOpcode refuses an item worth no
        // money. DestroyItemCount searches the bags before the bank, and maxcount 1 means there is
        // only ever the one copy to find.
        Optional<size_t> best;
        for (size_t i = 0; i < steps.size(); ++i)
        {
            if (player->HasItemCount(steps[i], 1, true))
            {
                best = i;
            }
        }

        if (!best.has_value())
        {
            return;
        }

        for (size_t i = 0; i < best.value(); ++i)
        {
            if (player->HasItemCount(steps[i], 1, true))
            {
                player->DestroyItemCount(steps[i], 1, true);
            }
        }
    }

    void AP_Character::CheckIsInLockedZone()
    {
        auto now = GameTime::GetGameTime();
        if (!itemsSynced || now < nextLockedZoneCheck)
        {
            return;
        }

        uint32 zone = player->GetZoneId();
        bool locked = IsZoneLocked(zone);
        nextLockedZoneCheck = now + std::chrono::seconds(1);

        if (!locked)
        {
            return;
        }

        // Flights may cross locked zones: CanActivateTaxi refuses the ones landing in one. A player on a
        // flight it doesn't see, such as a quest's, is sent back once they land.
        if (player->IsInFlight())
        {
            return;
        }

        if (const char* zoneName = GetZoneName(zone))
        {
            ChatHandler(player->GetSession()).SendSysMessage(fmt::format("|cFFFF0000{} is locked! Teleporting back...", zoneName));
        }
        else
        {
            ChatHandler(player->GetSession()).SendSysMessage("|cFFFF0000Entering locked zone! Teleporting back...");
        }

        lastUnlockedPosition.time = GameTime::GetGameTime();
        nextLockedZoneCheck = now + std::chrono::seconds(6);
        player->CastSpell(player, TRESPASSER_SPELL_ID, true); // Teleport visual effect + stun
        player->TeleportTo(lastUnlockedPosition.mapId, lastUnlockedPosition.x, lastUnlockedPosition.y, lastUnlockedPosition.z, lastUnlockedPosition.orientation);
    }

    bool AP_Character::CanActivateTaxi(const WorldPacket& packet)
    {
        if (!itemsSynced)
        {
            return true;
        }

        // Both open with the flight master's GUID. CMSG_ACTIVATETAXI follows it with the source and the
        // destination nodes, CMSG_ACTIVATETAXIEXPRESS with a node count and the route's nodes.
        size_t destinationPos = 12;
        if (packet.GetOpcode() == CMSG_ACTIVATETAXIEXPRESS)
        {
            uint32 nodeCount = packet.read<uint32>(8);
            if (!nodeCount)
            {
                return true;
            }

            destinationPos = 12 + 4 * size_t(nodeCount - 1);
        }

        // Only the destination counts, as flights may cross locked zones. Characters know some flight
        // paths from the start, such as their home capital's, so it can be in a locked zone.
        const TaxiNodesEntry* destination = sTaxiNodesStore.LookupEntry(packet.read<uint32>(destinationPos));
        if (!destination)
        {
            return true;
        }

        uint32 zone = player->GetMap()->GetZoneId(player->GetPhaseMask(), destination->x, destination->y, destination->z);
        if (!IsZoneLocked(zone))
        {
            return true;
        }

        if (const char* zoneName = GetZoneName(zone))
        {
            ChatHandler(player->GetSession()).SendSysMessage(fmt::format("|cFFFF0000{} is locked!", zoneName));
        }
        else
        {
            ChatHandler(player->GetSession()).SendSysMessage("|cFFFF0000That destination is locked!");
        }

        return false;
    }

    void AP_Character::RefreshDungeonFinderLocks()
    {
        if (!sLFGMgr->isOptionEnabled(lfg::LFG_OPTION_ENABLE_DUNGEON_FINDER | lfg::LFG_OPTION_ENABLE_RAID_BROWSER | lfg::LFG_OPTION_ENABLE_SEASONAL_BOSSES))
        {
            return;
        }

        sLFGMgr->InitializeLockedDungeons(player, player->GetGroup());
    }

    const char* AP_Character::GetZoneName(uint32 zoneId) const
    {
        // A DBC localized string can be absent for the session's locale, and fmt throws on a null
        // char const*.
        const AreaTableEntry* area = sAreaTableStore.LookupEntry(zoneId);
        const char* name = area ? area->area_name[player->GetSession()->GetSessionDbcLocale()] : nullptr;
        return name && *name ? name : nullptr;
    }

    void AP_Character::SavePosition()
    {
        if (GameTime::GetGameTime() - lastUnlockedPosition.time < std::chrono::seconds(15))
        {
            return;
        }

        // Positions along a flight path are in mid-air, often too high to survive the fall
        if (player->IsInFlight())
        {
            return;
        }

        uint32 zone = player->GetZoneId();
        if (!IsZoneLocked(zone))
        {
            lastUnlockedPosition = PlayerPosition(player->GetMapId(), player->GetPositionX(), player->GetPositionY(), player->GetPositionZ(), player->GetOrientation());
        }
    }

    void AP_Character::InitExperience()
    {
        LoadXPForLevel();
        SendExperienceBar();
    }

    void AP_Character::LoadXPForLevel()
    {
        // 0 from the realm's level cap up, which is where the table stops as well.
        xpForLevel = sObjectMgr->GetXPForLevel(apLevel);
    }

    void AP_Character::CheckLocation(int32 locationId)
    {
        checkedLocations.insert(locationId);
        ap->LocationChecks({ locationId });
        Database::AP_DatabasePreparedStatement* stmt = Database::ArchipelaWoWDatabase.GetPreparedStatement(Database::AP_REP_LOCATION_CHECK);
        stmt->SetArguments(player->GetGUID().GetCounter(), locationId);
        Database::ArchipelaWoWDatabase.Execute(stmt);
    }

    void AP_Character::CheckLocations(const std::list<int64>& locationIds)
    {
        if (locationIds.empty())
        {
            return;
        }

        ap->LocationChecks(locationIds);

        Database::AP_DatabaseTransaction trans = Database::ArchipelaWoWDatabase.BeginTransaction();
        for (int64 locationId : locationIds)
        {
            checkedLocations.insert(static_cast<int32>(locationId));
            Database::AP_DatabasePreparedStatement* stmt = Database::ArchipelaWoWDatabase.GetPreparedStatement(Database::AP_REP_LOCATION_CHECK);
            stmt->SetArguments(player->GetGUID().GetCounter(), static_cast<int32>(locationId));
            trans->Append(stmt);
        }
        Database::ArchipelaWoWDatabase.CommitTransaction(trans);
    }

    void AP_Character::MailItemReward(uint32 wowItemId, int64_t apItemId, int sender)
    {
        ItemTemplate const* itemTemplate = sObjectMgr->GetItemTemplate(wowItemId);
        if (!itemTemplate)
        {
            AP_LOG_ERROR("Invalid item ID {} received from Archipelago item {}!",
                wowItemId, apItemId);
            return;
        }

        MailSender mailSender = GetMailSender(sender);
        Item* reward = Item::CreateItem(itemTemplate->ItemId, 1, player);
        if (!reward)
        {
            AP_LOG_ERROR("Failed to create item {} ({}) for reward!",
                itemTemplate->ItemId, itemTemplate->Name1);
            return;
        }

        CharacterDatabaseTransaction trans = CharacterDatabase.BeginTransaction();
        reward->SaveToDB(trans);
        MailDraft(itemTemplate->Name1, "")
            .AddItem(reward)
            .SendMailTo(trans, MailReceiver(player, player->GetGUID().GetCounter()), mailSender);
        CharacterDatabase.CommitTransaction(trans);
    }

    MailSender AP_Character::GetMailSender(int sender)
    {
        MailSender mailSender(MAIL_NORMAL, 0, MAIL_STATIONERY_DEFAULT);
        if (sender == ap->GetPlayerNumber())
        {
            mailSender = MailSender(player);
        }
        else
        {
            std::string senderName = ap->GetPlayerAlias(sender);
            uint32 creature = sArchipelaWoW->GetCreatureTemplateForPlayer(senderName);
            mailSender = MailSender(MAIL_CREATURE, creature);
        }

        return mailSender;
    }

    void AP_Character::RelayChatToArchipelago(const std::string& text)
    {
        // Stripped up front rather than left to `Say()`: what the room echoes back is
        // what the server received, and the echo is recognized by comparing against it.
        std::string sent = Network::Client::StripUnprintable(text);

        if (!IsSlotConnected() || !ap->Say(sent))
        {
            return;
        }

        // The room broadcasts the message back to every slot, this one included. It is already
        // on screen, so the copy is remembered here and dropped when it comes around.
        pendingChatEchoes.push_back(sent);
        if (pendingChatEchoes.size() > MAX_PENDING_CHAT_ECHOES)
        {
            pendingChatEchoes.pop_front();
        }
    }

    void AP_Character::SendCommandToArchipelago(const std::string& command)
    {
        if (!IsSlotConnected())
        {
            ChatHandler(player->GetSession()).SendSysMessage("|cFFFF0000Not connected to the Archipelago server, the command was not sent.");
            return;
        }

        ap->Say(AP_COMMAND_MARKER + command);
    }

    std::vector<int64> AP_Character::GetUnhintedLocations() const
    {
        std::vector<int64> locations;
        for (int64 location : ap->GetMissingLocations())
        {
            if (!hintedLocations.contains(location))
            {
                locations.push_back(location);
            }
        }

        return locations;
    }

    std::string AP_Character::GetHintsKey() const
    {
        return fmt::format("_read_hints_{}_{}", ap->GetTeamNumber(), ap->GetPlayerNumber());
    }

    void AP_Character::APSlotConnectedHandler(const nlohmann::json& data)
    {
        if (!ap)
        {
            return;
        }

        AP_LOG_DEBUG("Slot data: {}", data.dump());

        // Parse everything before acting on it; a missing or mistyped field
        // (e.g. apworld/module version mismatch) throws and disconnects the
        // slot instead of leaving a half-initialized character.
        try
        {
            const auto& options = data.at("options");

            uint32 requiredClass = options.at("character_class").get<uint32>();
            if (requiredClass != player->getClass())
            {
                const ChrClassesEntry* slotClass = sChrClassesStore.LookupEntry(requiredClass);
                if (slotClass)
                {
                    auto locale = player->GetSession()->GetSessionDbcLocale();
                    std::string msg = fmt::format("|cFFFF0000This slot requires a {}! Disconnecting slot because of character class mismatch.", slotClass->name[locale]);
                    ChatHandler(player->GetSession()).SendSysMessage(msg);
                }
                run = false;
            }

            uint32 requiredRace = options.at("character_race").get<uint32>();
            if (requiredRace != player->getRace(true))
            {
                const ChrRacesEntry* slotRace = sChrRacesStore.LookupEntry(requiredRace);
                if (slotRace)
                {
                    auto locale = player->GetSession()->GetSessionDbcLocale();
                    std::string msg = fmt::format("|cFFFF0000This slot requires a {}! Disconnecting slot because of character race mismatch.", slotRace->name[locale]);
                    ChatHandler(player->GetSession()).SendSysMessage(msg);
                }
                run = false;
            }

            if (!run)
            {
                return;
            }

            deathLinkEnabled = options.at("death_link") == 1;

            // Per slot rather than per server: two players sharing a worldserver can run different
            // window widths, so the value travels with the slot instead of sitting in the config.
            uint32 levelWindow = options.at("gear_reward_level_window").get<uint32>();
            gearRewardLevelWindow = static_cast<uint8>(std::min<uint32>(levelWindow, STRONG_MAX_LEVEL));

            // Missing from seeds generated before the apworld had these options. A value of 0 keeps the
            // item out of the pool, so only one given outside it (start inventory, a server command) meets it.
            scrollOfDivinationHints = options.value("scroll_of_divination_hints", DEFAULT_SCROLL_OF_DIVINATION_HINTS);
            tomeOfInsightExperience = options.value("tome_of_insight_experience", DEFAULT_TOME_OF_INSIGHT_EXPERIENCE);
            soulstoneDurationMinutes = options.value("enduring_soulstone_duration", DEFAULT_SOULSTONE_DURATION_MINUTES);
            goldPouchMultiplier = options.value("gold_pouch_multiplier", DEFAULT_GOLD_POUCH_MULTIPLIER);
            shopPriceMultiplier = options.value("stone_shop_price_multiplier", DEFAULT_SHOP_PRICE_MULTIPLIER);
            // Missing from seeds generated before the apworld had a Progressive Level Cap
            progressiveLevelCap = options.value("randomize_level_ups", LEVEL_UPS_SHUFFLED) == LEVEL_UPS_PROGRESSIVE_LEVEL_CAP;

            const auto& locationData = data.at("locations");
            for (const auto& level : locationData.at("levels"))
            {
                locations.levels.AddLocation(level.at(0), level.at(1));
            }
            for (const auto& quest : locationData.at("quests"))
            {
                locations.quests.AddLocation(quest.at(0), quest.at(1));
            }
            for (const auto& achievement : locationData.at("achievements"))
            {
                locations.achievements.AddLocation(achievement.at(0), achievement.at(1));
            }
            for (const auto& boss : locationData.at("bosses"))
            {
                locations.bosses.AddLocation(boss.at(0), boss.at(1));
            }
            for (const auto& exploration : locationData.at("explorations"))
            {
                locations.explorations.AddLocation(exploration.at(0), exploration.at(1));
            }
            for (const auto& fp : locationData.at("flightpaths"))
            {
                locations.flightPaths.AddLocation(fp.at(0), fp.at(1));
            }
            // Missing from seeds generated before the apworld had faction leader checks
            if (locationData.contains("leaders"))
            {
                for (const auto& leader : locationData.at("leaders"))
                {
                    locations.leaders.AddLocation(leader.at(0), leader.at(1));
                }
            }
            for (const auto& spell : locationData.at("spells"))
            {
                locations.spells.AddLocation(spell.at(0), spell.at(1));
            }
            // Missing from seeds generated before the apworld had the Stone Shop
            if (locationData.contains("shop"))
            {
                for (const auto& shopItem : locationData.at("shop"))
                {
                    locations.shop.AddLocation(shopItem.at(0), shopItem.at(1));
                }
            }
            for (const auto& skill : locationData.at("skills"))
            {
                locations.skills.AddLocation(skill.at(0), skill.at(1), skill.at(2));
            }

            const auto& itemData = data.at("items");
            for (const auto& item : itemData.at("zones"))
            {
                const auto& pos = item.at(4);
                items.zones.AddItem(item.at(0), item.at(1), item.at(2), item.at(3),
                    pos.at(0), pos.at(1), pos.at(2), pos.at(3), pos.at(4), item.at(5));
            }
            for (const auto& item : itemData.at("items"))
            {
                items.items.AddItem(item.at(0), item.at(1));
            }
            for (const auto& item : itemData.at("gear"))
            {
                uint32 rawCategory = item.at(1).get<uint32>();
                Optional<Items::GearCategory> category = Items::GearCategoryFromValue(rawCategory);
                if (!category)
                {
                    throw std::runtime_error(fmt::format("unknown gear category {}", rawCategory));
                }
                items.gear.AddItem(item.at(0), category.value(), item.at(2));
            }
            for (const auto& item : itemData.at("progressive"))
            {
                uint32 rawType = item.at(1).get<uint32>();
                Optional<Items::ProgressiveType> type = Items::ProgressiveTypeFromValue(rawType);
                if (!type)
                {
                    throw std::runtime_error(fmt::format("unknown progressive type {}", rawType));
                }

                std::vector<uint32> steps = item.at(2).get<std::vector<uint32>>();

                if (type.value() == Items::ProgressiveType::Riding)
                {
                    // The ladder shares one item between its ranks, so the ranks themselves are
                    // registered by spell: that is what tells the trainer hooks these are the seed's
                    // to hand over, and what each one waits on a character reaching. The levels the
                    // slot sends are wanted here and nowhere else, so they go no further.
                    std::vector<uint32> levels = item.at(3).get<std::vector<uint32>>();
                    for (size_t i = 0; i < steps.size(); ++i)
                    {
                        items.spells.AddTrainerSpell(steps[i], i < levels.size() ? static_cast<uint8>(levels[i]) : 0);
                    }
                }

                items.progressive.AddItem(item.at(0), type.value(), std::move(steps));
            }
            for (const auto& item : itemData.at("spells"))
            {
                items.spells.AddItem(item.at(0), item.at(1), item.at(2), item.at(3).get<std::vector<uint32>>());
            }
            // Missing from seeds generated before the apworld sent heirlooms by kind
            if (itemData.contains("heirlooms"))
            {
                const auto& heirloomData = itemData.at("heirlooms");
                auto readPiece = [&](const char* key)
                    {
                        const auto& piece = heirloomData.at(key);
                        return Items::HeirloomPiece{ piece.at(0).get<int64_t>(), piece.at(1).get<uint32>(), piece.at(2).get<uint32>() };
                    };
                items.heirlooms.shoulders = readPiece("shoulders");
                items.heirlooms.chest = readPiece("chest");
                items.heirlooms.trinket = readPiece("trinket");

                const auto& weaponData = heirloomData.at("weapon");
                items.heirlooms.weapon = weaponData.at(0);
                items.heirlooms.weaponSlots = static_cast<uint8>(std::min<uint32>(weaponData.at(1).get<uint32>(), Items::MAX_HEIRLOOM_WEAPON_SLOTS));
                items.heirlooms.weaponChoices = weaponData.at(2).get<std::vector<uint32>>();
            }
            // Missing from seeds generated before the apworld had world buffs
            if (itemData.contains("world_buffs"))
            {
                const auto& worldBuffData = itemData.at("world_buffs");
                items.worldBuffs.apItemId = worldBuffData.at(0);
                items.worldBuffs.melee = worldBuffData.at(1).get<std::vector<uint32>>();
                items.worldBuffs.caster = worldBuffData.at(2).get<std::vector<uint32>>();
            }
            // Missing from seeds generated before the apworld had traps
            if (itemData.contains("traps"))
            {
                for (const auto& [key, itemId] : itemData.at("traps").items())
                {
                    if (Optional<Items::TrapType> type = Items::TrapTypeFromKey(key))
                    {
                        items.traps.items[itemId.get<int64_t>()] = type.value();
                    }
                }
            }
            items.levels = itemData.at("levels");
            items.goldPouch = itemData.at("money");
            items.friendTeleport = itemData.at("stone").at("teleport_to_friend");

            goalAchievementId = data.at("goal");
            maxLevel = data.at("maxlevel");
        }
        catch (const std::exception& ex)
        {
            AP_LOG_ERROR("Invalid slot data received: {}", ex.what());
            ChatHandler(player->GetSession()).SendSysMessage("|cFFFF0000Invalid slot data received from the Archipelago server (apworld/module version mismatch?). Disconnecting.");
            run = false;
            return;
        }

        if (deathLinkEnabled && std::find(tags.begin(), tags.end(), "DeathLink") == tags.end())
        {
            tags.push_back("DeathLink");
            ap->ConnectUpdate(0b111, tags);
        }

        // The character's level follows the experience in this mode, and is saved apart from it
        if (progressiveLevelCap && player->GetLevel() < apLevel)
        {
            player->GiveLevel(apLevel);
        }

        apStone.CreateItem();
        SaveToDatabase();
        SendExperienceBar();
        SyncLocationChecks();

        ap->Get({ GetHintsKey() });
        ap->SetNotify({ GetHintsKey() });

        // What the shop's items hold, for it to show. Not hinted yet: that waits for the shop to be opened.
        std::list<int64_t> shopLocations;
        for (const auto& shopItem : locations.shop.GetItems())
        {
            shopLocations.push_back(shopItem.locationId);
        }
        if (!shopLocations.empty())
        {
            ap->LocationScouts(shopLocations, 0);
        }

        // For the launcher's tracker portrait: 0 male, 1 female
        ap->Set(ap->GetPlayerNumber(), "gender", player->getGender());
        // For the tracker too, which only knows the level items: with a Progressive Level Cap, the level isn't their count
        ap->Set(ap->GetPlayerNumber(), "level", player->GetLevel());
        // On every connection, as the quests done while disconnected weren't sent
        SendRewardedQuests();

        // Once per login: from here on they're checked as they're done, and a reconnection resends those
        if (!missedProgressCaughtUp)
        {
            CatchUpMissedProgress();
            missedProgressCaughtUp = true;
        }

        ap->GetDataPackage(ap->GetAllGames());
    }

    void AP_Character::APSocketErrorHandler(const std::string& error)
    {
        AP_LOG_ERROR("Archipelago socket error: {}", error);
    }

    void AP_Character::APSocketDisconnectedHandler()
    {
        AP_LOG_WARN("Disconnected from Archipelago server");
        ChatHandler(player->GetSession()).SendSysMessage("|cFFFF0000Disconnected from Archipelago server");

        pendingChatEchoes.clear();
    }

    void AP_Character::APBouncedHandler(const nlohmann::json& packet)
    {
        if (!packet.contains("tags") || !packet["tags"].is_array())
        {
            return;
        }

        std::list<std::string> tags = packet["tags"];

        bool deathlink = (std::find(tags.begin(), tags.end(), "DeathLink") != tags.end());
        if (deathlink && deathLinkEnabled)
        {
            if (!packet.contains("data") || !packet["data"].is_object())
            {
                return;
            }

            const auto& data = packet["data"];
            std::string cause = data.value("cause", "");
            std::string source = data.value("source", "");

            // DeathLink bounces come from other games' implementations; some
            // omit the timestamp, so fall back to "now".
            double timestamp = data.contains("time") && data["time"].is_number()
                ? data["time"].get<double>()
                : ap->GetServerTime();

            if (timestamp > lastDeathTime && player->IsAlive())
            {
                lastDeathTime = timestamp;
                std::string message = fmt::format("You have been killed by |cFFFFF380{}|r", source, cause);
                if (!cause.empty())
                {
                    message += fmt::format(" ({})", cause);
                }
                ChatHandler(player->GetSession()).SendSysMessage(message);
                player->Kill(player, player, false);
            }
        }
    }

    void AP_Character::APRoomInfoHandler()
    {
        if (!ap)
        {
            return;
        }

        // Fetch our own and the server's data package before connecting the
        // slot, so the initial item/location messages render proper names.
        // The remaining games are fetched after the slot is connected.
        ap->GetDataPackage({ AP_GAME_NAME, "Archipelago" });
    }

    void AP_Character::APDataPackageHandler(const nlohmann::json& data)
    {
        if (!ap)
        {
            return;
        }

        size_t games = data.contains("games") ? data["games"].size() : 0;
        AP_LOG_INFO("Data package updated ({} games)", games);

        if (ap->GetState() < Network::Client::State::SlotConnected)
        {
            ConnectAPSlot();
        }
    }

    void AP_Character::APReceivedItemsHandler(const std::list<Network::Client::NetworkItem>& items)
    {
        AP_LOG_DEBUG("Received {} items", items.size());

        int newItemIndex = itemIndex;
        int newCountedItemIndex = countedItemIndex;
        uint32 movementSpeedBefore = GetProgressiveStep(Items::ProgressiveType::MovementSpeed);
        size_t unlockedZonesBefore = unlockedZones.size();

        for (const auto& item : items)
        {
            bool alreadyRewarded = itemIndex >= item.index;
            // countedItemIndex, unlike itemIndex, is not persisted: progressive bonuses live only
            // in memory and are rebuilt from the item list the server replays on every connection.
            bool alreadyCounted = countedItemIndex >= item.index;
            int sender = item.player;

            if (item.index > newItemIndex)
            {
                newItemIndex = item.index;
            }
            if (item.index > newCountedItemIndex)
            {
                newCountedItemIndex = item.index;
            }

            AP_LOG_DEBUG("Received item: index {}, sender {}, item ID {}, flags {}, already rewarded {}",
                item.index, sender, item.item, item.flags, alreadyRewarded);
            RewardItem(item.item, alreadyRewarded, alreadyCounted, sender);
        }

        countedItemIndex = newCountedItemIndex;

        if (GetProgressiveStep(Items::ProgressiveType::MovementSpeed) != movementSpeedBefore)
        {
            ApplyMovementSpeedBonus();
        }

        // The safety net behind OnPlayerAfterTakeItemFromMail, which does the tidying up as tiers are
        // actually collected. This catches anything that hook missed -- items collected while the
        // slot was disconnected, or a tier that arrived before the module was installed -- and
        // costs nothing when there is nothing to sweep.
        RemoveOutgrownProgressiveItems(Items::ProgressiveType::Food);
        RemoveOutgrownProgressiveItems(Items::ProgressiveType::Drink);

        // Runs after the loop above, so every spell the multiworld has already handed over has been
        // recorded and only the ones the character was never meant to have are taken back.
        RemoveUngrantedSpells();

        // The buffs that waited for the slot data, as on a resurrection before the slot connected
        ApplyPendingWorldBuffs();

        // The core recomputes the locks on login, level and group changes, but not as zone items arrive
        if (!itemsSynced || unlockedZones.size() != unlockedZonesBefore)
        {
            RefreshDungeonFinderLocks();
        }

        if (newItemIndex != itemIndex)
        {
            itemIndex = newItemIndex;
            SaveToDatabase();
        }

        itemsSynced = true;
    }

    void AP_Character::APPrintJsonHandler(const Network::Client::PrintJson& msg)
    {
        if (!ap || !run)
        {
            return;
        }

        if (msg.type == "Chat" && msg.slot == ap->GetPlayerNumber())
        {
            auto echo = std::find(pendingChatEchoes.begin(), pendingChatEchoes.end(), msg.message);
            if (echo != pendingChatEchoes.end())
            {
                pendingChatEchoes.erase(echo);
                return;
            }
        }

        std::string str = ap->RenderJson(msg.data, Network::Client::RenderFormat::Ansi);
        str = ConvertANSIColoredString(str);
        ChatHandler(player->GetSession()).SendSysMessage(str);
    }

    void AP_Character::APSlotRefusedHandler(const std::list<std::string>& errors)
    {
        if (!player)
        {
            return;
        }

        std::string joined;
        bool first = true;
        for (const auto& s : errors) {
            if (!first)
            {
                joined += ", ";
            }
            joined += s;
            first = false;
        }

        AP_LOG_ERROR("Connection to slot {} refused: {}", slot, joined);
        ChatHandler(player->GetSession()).SendSysMessage(fmt::format("|cFFFF0000Connection to slot |cFFFF00FF{}|cFFFF0000 refused: {}|r", slot, joined));

        run = false;
    }

    void AP_Character::APMessageErrorHandler(const std::string& error)
    {
        AP_LOG_ERROR("APClient message processing error: {}", error);
    }

    void AP_Character::APDataStorageHandler(const std::string& key, const nlohmann::json& value)
    {
        if (key != GetHintsKey() || !value.is_array())
        {
            return;
        }

        // The slot's hints also list where its own items are, in other worlds.
        hintedLocations.clear();
        for (const auto& hint : value)
        {
            if (hint.at("finding_player").get<int>() == ap->GetPlayerNumber())
            {
                hintedLocations.insert(hint.at("location").get<int64>());
            }
        }
    }

    std::string AP_Character::ConvertANSIColoredString(const std::string& str)
    {
        // Map ANSI codes to |cAARRGGBB format
        static const std::unordered_map<std::string, std::string> ansiToHex = {
            {"\x1b[31m", "|cFFFF0000"}, // red
            {"\x1b[32m", "|cFF00FF00"}, // green
            {"\x1b[33m", "|cFFFFF380"}, // yellow
            {"\x1b[34m", "|cFF0050FF"}, // blue
            {"\x1b[35m", "|cFFFF00FF"}, // magenta
            {"\x1b[36m", "|cFF00FFFF"}, // cyan
            {"\x1b[38:5:219m", "|cFFFF77FF"}, // plum
            {"\x1b[38:5:62m",  "|cFF5F5FD7"}, // slateblue
            {"\x1b[38:5:210m", "|cFFFF8787"}, // salmon
            {"\x1b[90m", "|cFF808080"}, // gray/grey
            {"\x1b[0m", "|r"} // reset
        };

        std::string result;
        result.reserve(str.size());

        for (size_t i = 0; i < str.size(); )
        {
            bool matched = false;

            for (const auto& [ansi, replacement] : ansiToHex)
            {
                if (str.compare(i, ansi.size(), ansi) == 0)
                {
                    result += replacement;
                    i += ansi.size();
                    matched = true;
                    break;
                }
            }

            if (!matched)
            {
                result += str[i];
                ++i;
            }
        }

        return result;
    }

    std::string AP_Character::GenerateUUID()
    {
        return boost::uuids::to_string(boost::uuids::random_generator()());
    }
}
