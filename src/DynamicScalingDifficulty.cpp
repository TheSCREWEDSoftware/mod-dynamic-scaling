/*
 * mod-dynamic-scaling: personal levelling difficulty (Temucraft.Difficulty.*, .temucraft difficulty).
 *
 * Each player picks a few creature settings for themselves, inside the limits the server sets:
 *   damage      Rate.Creature.<Normal|Elite|Rare|RareElite|WorldBoss>.Damage       damage creatures deal to you
 *   spelldamage Rate.Creature.<...>.SpellDamage                                   their spell damage to you
 *   hp          Rate.Creature.<...>.HP                                            their health, for your damage
 *   aggro       Rate.Creature.Aggro                                               how far creatures notice you
 *   leash       CreatureLeashRadius                                               how far they chase you from home
 * The worldserver.conf values stay the base: a player's value works as (player value / worldserver value).
 *
 * How each one is applied without core changes:
 *   damage, spell damage  UnitScript damage hooks scale what a creature deals to the player (or their pet). Weapon
 *                         attacks and weapon-based spells use Damage, the other spells SpellDamage.
 *   hp                    "Effective" health: what the player (or their pet) deals to a creature is divided by the
 *                         player's factor. The health bar is the creature's own; it just goes down slower or faster.
 *   aggro                 A hidden server-side aura (spell_dbc, SPELL_AURA_MOD_DETECTED_RANGE) adds or removes yards
 *                         on the player before the core multiplies by Rate.Creature.Aggro: about 20 * (factor - 1)
 *                         yards, the core's base radius for a creature of your level. Approximate by design.
 *   leash                 A creature fighting the player goes home once it is further from home than the player's
 *                         leash. Only shorter than the worldserver value works: the core's own leash comes first.
 *                         For longer leashes, raise CreatureLeashRadius to the largest value allowed (the Max).
 * Not possible without a core hook (global only): MonsterSight, CreatureFamilyAssistanceRadius / Delay / Period,
 * CreatureFamilyFleeAssistanceRadius, CreatureFamilyFleeDelay (see the README).
 *
 * Bots never choose: a bot follows its group's real leader (GroupReferencePlayer), else the server defaults; bots
 * are left out of averages and votes.
 * Groups (Temucraft.Difficulty.GroupMode): 3 each player keeps their own; 1 the server picks (the group average, or
 * the server's defaults: GroupMode.ServerPicks); 2 the group votes for one member's settings (ties are random
 * between the picked ones). Bots never count.
 */

#include "Chat.h"
#include "ChatCommand.h"
#include "Config.h"
#include "Creature.h"
#include "CreatureAI.h"
#include "DatabaseEnv.h"
#include "DynamicScaling.h"
#include "GameTime.h"
#include "Group.h"
#include "GroupMgr.h"
#include "Log.h"
#include "Map.h"
#include "ObjectAccessor.h"
#include "Player.h"
#include "ScriptMgr.h"
#include "SpellAuraEffects.h"
#include "SpellInfo.h"
#include "SpellMgr.h"
#include "StringConvert.h"
#include "TemucraftSettingsRegistry.h"
#include "World.h"
#include "WorldConfig.h"
#include "WorldSession.h"

#include <array>
#include <cmath>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

using namespace Acore::ChatCommands;

namespace
{
    // rank order of the worldserver keys: Normal, Elite, Rare, RareElite, WorldBoss
    enum Setting : uint8
    {
        S_AGGRO = 0,
        S_LEASH,
        S_DAMAGE,                 // + rank index (5)
        S_SPELL = S_DAMAGE + 5,   // + rank index (5)
        S_HP = S_SPELL + 5,       // + rank index (5)
        S_COUNT = S_HP + 5
    };

    char const* const RankKey[5] = { "Normal", "Elite.Elite", "Elite.RARE", "Elite.RAREELITE", "Elite.WORLDBOSS" };
    char const* const RankName[5] = { "", ".elite", ".rare", ".rareelite", ".worldboss" };

    // CreatureTemplate::rank (0 normal, 1 elite, 2 rare elite, 3 world boss, 4 rare) -> rank index above
    uint8 RankIndex(uint32 rank)
    {
        switch (rank)
        {
            case 1: return 1;
            case 2: return 3;
            case 3: return 4;
            case 4: return 2;
            default: return 0;
        }
    }

    std::string SettingName(uint8 s)
    {
        if (s == S_AGGRO) return "aggro";
        if (s == S_LEASH) return "leash";
        if (s < S_SPELL) return std::string("damage") + RankName[s - S_DAMAGE];
        if (s < S_HP) return std::string("spelldamage") + RankName[s - S_SPELL];
        return std::string("hp") + RankName[s - S_HP];
    }

    // The worldserver.conf key the setting mirrors (also the middle of its Temucraft.Difficulty.* keys)
    std::string WorldKey(uint8 s)
    {
        if (s == S_AGGRO) return "Rate.Creature.Aggro";
        if (s == S_LEASH) return "CreatureLeashRadius";
        if (s < S_SPELL) return std::string("Rate.Creature.") + RankKey[s - S_DAMAGE] + ".Damage";
        if (s < S_HP) return std::string("Rate.Creature.") + RankKey[s - S_SPELL] + ".SpellDamage";
        return std::string("Rate.Creature.") + RankKey[s - S_HP] + ".HP";
    }

    // The value the core uses (worldserver.conf)
    float WorldValue(uint8 s)
    {
        static ServerConfigs const damage[5] = { RATE_CREATURE_NORMAL_DAMAGE, RATE_CREATURE_ELITE_ELITE_DAMAGE,
            RATE_CREATURE_ELITE_RARE_DAMAGE, RATE_CREATURE_ELITE_RAREELITE_DAMAGE, RATE_CREATURE_ELITE_WORLDBOSS_DAMAGE };
        static ServerConfigs const spell[5] = { RATE_CREATURE_NORMAL_SPELLDAMAGE, RATE_CREATURE_ELITE_ELITE_SPELLDAMAGE,
            RATE_CREATURE_ELITE_RARE_SPELLDAMAGE, RATE_CREATURE_ELITE_RAREELITE_SPELLDAMAGE,
            RATE_CREATURE_ELITE_WORLDBOSS_SPELLDAMAGE };
        static ServerConfigs const hp[5] = { RATE_CREATURE_NORMAL_HP, RATE_CREATURE_ELITE_ELITE_HP, RATE_CREATURE_ELITE_RARE_HP,
            RATE_CREATURE_ELITE_RAREELITE_HP, RATE_CREATURE_ELITE_WORLDBOSS_HP };
        if (s == S_AGGRO) return sWorld->getRate(RATE_CREATURE_AGGRO);
        if (s == S_LEASH) return sWorld->getFloatConfig(CONFIG_CREATURE_LEASH_RADIUS);
        if (s < S_SPELL) return sWorld->getRate(damage[s - S_DAMAGE]);
        if (s < S_HP) return sWorld->getRate(spell[s - S_SPELL]);
        return sWorld->getRate(hp[s - S_HP]);
    }

    enum class GroupMode : uint8 { ServerPicks = 1, Vote = 2, Own = 3 };

    struct Limits { float def = 1.0f, min = 1.0f, max = 1.0f; };

    struct DifficultyConfig
    {
        bool enable = true;
        bool perAccount = false;
        bool instances = true;
        GroupMode groupMode = GroupMode::Own;
        bool serverPicksDefaults = false;   // GroupMode 1: 0 the group average, 1 the server's defaults
        uint32 voteTimeout = 60;            // seconds
        uint32 aggroSpell = 150101;
        float aggroBaseYards = 20.0f;
        std::array<Limits, S_COUNT> limits;
        std::array<float, S_COUNT> world;   // worldserver values, read with the config
    } dcfg;

    constexpr float UNSET = -1.0f;

    struct PlayerData
    {
        uint32 account = 0;
        bool bot = false;
        std::array<float, S_COUNT> own;       // stored values (UNSET = server default)
        std::array<float, S_COUNT> factor;    // in effect now (own or group), as value / worldserver value
        std::array<float, S_COUNT> value;     // in effect now, absolute
    };

    std::shared_mutex lock;   // players is read from every map thread
    std::unordered_map<ObjectGuid::LowType, PlayerData> players;

    struct GroupVote
    {
        std::map<ObjectGuid::LowType, ObjectGuid::LowType> ballots;   // voter -> chosen member
        ObjectGuid::LowType chosen = 0;
        time_t endsAt = 0;
        bool open = false;
    };
    std::unordered_map<ObjectGuid::LowType, GroupVote> votes;   // group -> vote (world thread only)

    float OwnValue(PlayerData const& data, uint8 s)
    {
        Limits const& l = dcfg.limits[s];
        if (data.own[s] == UNSET)
            return l.def;
        return std::clamp(data.own[s], l.min, l.max);
    }

    std::vector<Player*> RealMembers(Group* group)
    {
        std::vector<Player*> out;
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player* member = ref->GetSource())
                if (!DynamicScalingMgr::IsBot(member))
                    out.push_back(member);
        return out;
    }

    // What is in effect for one player now; call with the lock held for writing
    void Recompute(Player* player)
    {
        auto itr = players.find(player->GetGUID().GetCounter());
        if (itr == players.end())
            return;
        PlayerData& data = itr->second;

        std::array<float, S_COUNT> value;
        for (uint8 s = 0; s < S_COUNT; ++s)
            value[s] = OwnValue(data, s);

        // Bots: what their group's real leader has in effect, else the server defaults
        if (data.bot)
        {
            Player* reference = DynamicScalingMgr::GroupReferencePlayer(player);
            auto ref = reference ? players.find(reference->GetGUID().GetCounter()) : players.end();
            if (ref != players.end())
            {
                Recompute(reference);
                value = ref->second.value;
            }
            else
                for (uint8 s = 0; s < S_COUNT; ++s)
                    value[s] = dcfg.limits[s].def;
            data.value = value;
            for (uint8 s = 0; s < S_COUNT; ++s)
                data.factor[s] = dcfg.world[s] > 0.0f ? value[s] / dcfg.world[s] : 1.0f;
            return;
        }

        Group* group = player->GetGroup();
        if (group && dcfg.groupMode != GroupMode::Own && !data.bot)
        {
            std::vector<Player*> members = RealMembers(group);
            if (members.size() >= 2)
            {
                if (dcfg.groupMode == GroupMode::ServerPicks)
                {
                    for (uint8 s = 0; s < S_COUNT; ++s)
                    {
                        if (dcfg.serverPicksDefaults)
                        {
                            value[s] = dcfg.limits[s].def;
                            continue;
                        }
                        float sum = 0.0f;
                        uint32 count = 0;
                        for (Player* member : members)
                        {
                            auto m = players.find(member->GetGUID().GetCounter());
                            sum += m != players.end() ? OwnValue(m->second, s) : dcfg.limits[s].def;
                            ++count;
                        }
                        value[s] = count ? sum / float(count) : dcfg.limits[s].def;
                    }
                }
                else
                {
                    auto v = votes.find(group->GetGUID().GetCounter());
                    auto chosen = v != votes.end() && v->second.chosen ? players.find(v->second.chosen) : players.end();
                    for (uint8 s = 0; s < S_COUNT; ++s)
                        value[s] = chosen != players.end() ? OwnValue(chosen->second, s) : dcfg.limits[s].def;
                }
            }
        }

        data.value = value;
        for (uint8 s = 0; s < S_COUNT; ++s)
            data.factor[s] = dcfg.world[s] > 0.0f ? value[s] / dcfg.world[s] : 1.0f;
    }

    // The aggro aura on the player: yards added or taken before the core's Rate.Creature.Aggro (world thread)
    void UpdateAggroAura(Player* player, float factor)
    {
        if (!dcfg.aggroSpell || !sSpellMgr->GetSpellInfo(dcfg.aggroSpell))
            return;
        int32 yards = dcfg.enable && dcfg.world[S_AGGRO] > 0.0f ?
            int32(std::lround(dcfg.aggroBaseYards * (factor - 1.0f))) : 0;
        yards = std::clamp(yards, -40, 45);
        if (!yards)
        {
            if (player->HasAura(dcfg.aggroSpell))
                player->RemoveAurasDueToSpell(dcfg.aggroSpell);
            return;
        }
        if (!player->HasAura(dcfg.aggroSpell))
            player->AddAura(dcfg.aggroSpell, player);
        if (AuraEffect* effect = player->GetAuraEffect(dcfg.aggroSpell, EFFECT_0))
            if (effect->GetAmount() != yards)
                effect->ChangeAmount(yards);
    }

    void RefreshPlayer(Player* player)
    {
        float aggro = 1.0f;
        {
            std::unique_lock guard(lock);
            Recompute(player);
            auto itr = players.find(player->GetGUID().GetCounter());
            if (itr == players.end())
                return;
            aggro = itr->second.factor[S_AGGRO];
        }
        UpdateAggroAura(player, aggro);
    }

    void RefreshGroup(Group* group)
    {
        if (!group)
            return;
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player* member = ref->GetSource())
                RefreshPlayer(member);
    }

    void RefreshAll()
    {
        std::vector<Player*> online;
        {
            std::shared_lock guard(*HashMapHolder<Player>::GetLock());
            for (auto const& [guid, player] : ObjectAccessor::GetPlayers())
                if (player && player->IsInWorld())
                    online.push_back(player);
        }
        for (Player* player : online)
            RefreshPlayer(player);
    }

    // The factor in effect for this player (1 when unknown); safe from map threads
    float Factor(Player const* player, uint8 s)
    {
        if (!player)
            return 1.0f;
        std::shared_lock guard(lock);
        auto itr = players.find(player->GetGUID().GetCounter());
        return itr != players.end() ? itr->second.factor[s] : 1.0f;
    }

    void LoadConfig()
    {
        dcfg.enable = sConfigMgr->GetOption<bool>("Temucraft.Difficulty.Enable", true);
        dcfg.perAccount = sConfigMgr->GetOption<uint32>("Temucraft.Difficulty.Storage", 0) == 1;
        dcfg.instances = sConfigMgr->GetOption<bool>("Temucraft.Difficulty.Instances", true);
        uint32 mode = sConfigMgr->GetOption<uint32>("Temucraft.Difficulty.GroupMode", 3);
        dcfg.groupMode = mode == 1 ? GroupMode::ServerPicks : mode == 2 ? GroupMode::Vote : GroupMode::Own;
        dcfg.serverPicksDefaults = sConfigMgr->GetOption<uint32>("Temucraft.Difficulty.GroupMode.ServerPicks", 0) == 1;
        dcfg.voteTimeout = sConfigMgr->GetOption<uint32>("Temucraft.Difficulty.Vote.Timeout", 60);
        dcfg.aggroSpell = sConfigMgr->GetOption<uint32>("Temucraft.Difficulty.Aggro.SpellId", 150101);
        dcfg.aggroBaseYards = sConfigMgr->GetOption<float>("Temucraft.Difficulty.Aggro.BaseYards", 20.0f);
        for (uint8 s = 0; s < S_COUNT; ++s)
        {
            float world = WorldValue(s);
            dcfg.world[s] = world;
            // without config rows: rates from half to double the worldserver value, the leash only shorter
            float defMin = s == S_LEASH ? world * 0.5f : world * 0.5f;
            float defMax = s == S_LEASH ? world : s == S_AGGRO ? world * 1.5f : world * 2.0f;
            std::string key = "Temucraft.Difficulty." + WorldKey(s);
            Limits& l = dcfg.limits[s];
            l.def = sConfigMgr->GetOption<float>(key + ".Default", world, false);
            l.min = sConfigMgr->GetOption<float>(key + ".Min", defMin, false);
            l.max = sConfigMgr->GetOption<float>(key + ".Max", defMax, false);
            if (l.min > l.max)
                std::swap(l.min, l.max);
            l.def = std::clamp(l.def, l.min, l.max);
        }
    }

    void RegisterDifficultyChoices();   // the Temucraft Settings window (end of this file)

    void LoadPlayer(Player* player)
    {
        PlayerData data;
        data.account = player->GetSession()->GetAccountId();
        data.bot = DynamicScalingMgr::IsBot(player);
        data.own.fill(UNSET);
        data.factor.fill(1.0f);
        data.value = dcfg.world;
        if (!data.bot)
        {
            uint32 owner = dcfg.perAccount ? data.account : player->GetGUID().GetCounter();
            if (QueryResult result = CharacterDatabase.Query("SELECT `setting`, `value` FROM `mod_temucraft_difficulty` "
                "WHERE `scope` = {} AND `owner` = {}", dcfg.perAccount ? 1 : 0, owner))
            {
                do
                {
                    std::string name = result->Fetch()[0].Get<std::string>();
                    float value = result->Fetch()[1].Get<float>();
                    for (uint8 s = 0; s < S_COUNT; ++s)
                        if (SettingName(s) == name)
                            data.own[s] = value;
                } while (result->NextRow());
            }
        }
        {
            std::unique_lock guard(lock);
            players[player->GetGUID().GetCounter()] = data;
        }
        RefreshPlayer(player);
    }

    // The player whose settings count for this unit: itself, or the player owning the pet / guardian / totem
    Player* SettingsOwner(Unit* unit)
    {
        return unit ? unit->GetCharmerOrOwnerPlayerOrPlayerItself() : nullptr;
    }

    // A creature that fights for itself (not a player's pet, charm or guardian)
    Creature* WildCreature(Unit* unit)
    {
        Creature* creature = unit ? unit->ToCreature() : nullptr;
        if (!creature || creature->GetCharmerOrOwnerGUID().IsPlayer() || !creature->GetCreatureTemplate())
            return nullptr;
        return creature;
    }

    bool Applies(Unit const* unit)
    {
        if (!dcfg.enable || !unit || !unit->GetMap())
            return false;
        Map const* map = unit->GetMap();
        if (map->IsBattlegroundOrArena())
            return false;
        return dcfg.instances || !map->Instanceable();
    }

    // creature -> player damage: Damage for weapon attacks, SpellDamage for the rest
    void ScaleDamageTaken(Unit* target, Unit* attacker, float& damage, SpellInfo const* spellInfo)
    {
        if (!Applies(target))
            return;
        Creature* creature = WildCreature(attacker);
        Player* player = creature ? SettingsOwner(target) : nullptr;
        if (!player)
            return;
        uint8 rank = RankIndex(creature->GetCreatureTemplate()->rank);
        bool weapon = !spellInfo || spellInfo->DmgClass == SPELL_DAMAGE_CLASS_MELEE ||
            spellInfo->DmgClass == SPELL_DAMAGE_CLASS_RANGED;
        damage *= Factor(player, (weapon ? S_DAMAGE : S_SPELL) + rank);
    }

    // player -> creature damage: divided by the player's HP factor (effective health)
    void ScaleDamageDealt(Unit* target, Unit* attacker, float& damage)
    {
        if (!Applies(target))
            return;
        Creature* creature = WildCreature(target);
        Player* player = creature ? SettingsOwner(attacker) : nullptr;
        if (!player)
            return;
        float factor = Factor(player, S_HP + RankIndex(creature->GetCreatureTemplate()->rank));
        if (factor > 0.0f)
            damage /= factor;
    }

    template <typename T>
    void Scale(Unit* target, Unit* attacker, T& damage, SpellInfo const* spellInfo)
    {
        if (!dcfg.enable || damage <= 0 || !target || !attacker)
            return;
        float value = float(damage);
        ScaleDamageTaken(target, attacker, value, spellInfo);
        ScaleDamageDealt(target, attacker, value);
        damage = T(std::max(0.0f, std::round(value)));
    }

    std::string Format(uint8 s, float value)
    {
        return s == S_LEASH ? Acore::StringFormat("{:.0f} yd", value) : Acore::StringFormat("{:.2f}", value);
    }

    Player* FindMember(Player* player, std::string const& name)
    {
        if (name == "me" || name == "self")
            return player;
        Group* group = player->GetGroup();
        if (!group)
            return nullptr;
        for (Player* member : RealMembers(group))
        {
            std::string memberName = member->GetName();
            if (memberName.size() == name.size() && std::equal(name.begin(), name.end(), memberName.begin(),
                [](char a, char b) { return std::tolower(uint8(a)) == std::tolower(uint8(b)); }))
                return member;
        }
        return nullptr;
    }

    void ShowValues(ChatHandler* handler, Player* subject, bool limits)
    {
        std::shared_lock guard(lock);
        auto itr = players.find(subject->GetGUID().GetCounter());
        if (itr == players.end())
            return;
        PlayerData const& data = itr->second;
        for (uint8 s = 0; s < S_COUNT; ++s)
        {
            Limits const& l = dcfg.limits[s];
            if (limits)
                handler->PSendSysMessage("  {}: {} (yours {}{}; allowed {} - {}, server {})", SettingName(s),
                    Format(s, data.value[s]), Format(s, OwnValue(data, s)), data.own[s] == UNSET ? ", default" : "",
                    Format(s, l.min), Format(s, l.max), Format(s, l.def));
            else
                handler->PSendSysMessage("  {}: {}", SettingName(s), Format(s, OwnValue(data, s)));
        }
    }

    void AnnounceToGroup(Group* group, std::string const& text)
    {
        for (Player* member : RealMembers(group))
            ChatHandler(member->GetSession()).SendSysMessage(text);
    }

    void OpenVote(Group* group)
    {
        if (dcfg.groupMode != GroupMode::Vote || !group)
            return;
        GroupVote& vote = votes[group->GetGUID().GetCounter()];
        vote.ballots.clear();
        vote.chosen = 0;
        vote.open = RealMembers(group).size() >= 2;
        vote.endsAt = GameTime::GetGameTime().count() + dcfg.voteTimeout;
        if (vote.open)
            AnnounceToGroup(group, Acore::StringFormat("|cff66ccff[Difficulty]|r Your group picks whose difficulty settings it "
                "uses: .temucraft difficulty vote <name> (or me). .temucraft difficulty preview <name> shows them. The vote "
                "ends when everyone voted or in {} seconds; until then the server's settings apply.", dcfg.voteTimeout));
        RefreshGroup(group);
    }

    void CloseVote(Group* group, GroupVote& vote)
    {
        std::vector<Player*> members = RealMembers(group);
        std::map<ObjectGuid::LowType, uint32> tally;
        for (auto const& [voter, choice] : vote.ballots)
            if (std::any_of(members.begin(), members.end(), [&](Player* m) { return m->GetGUID().GetCounter() == choice; }))
                ++tally[choice];
        std::vector<ObjectGuid::LowType> best;
        uint32 most = 0;
        for (auto const& [choice, count] : tally)
        {
            if (count > most)
            {
                most = count;
                best.clear();
            }
            if (count == most)
                best.push_back(choice);
        }
        if (best.empty())   // nobody voted: one of the members, at random
            for (Player* member : members)
                best.push_back(member->GetGUID().GetCounter());
        vote.open = false;
        vote.chosen = best.empty() ? 0 : best[urand(0, best.size() - 1)];
        std::string name = "the server";
        for (Player* member : members)
            if (member->GetGUID().GetCounter() == vote.chosen)
                name = member->GetName();
        AnnounceToGroup(group, Acore::StringFormat("|cff66ccff[Difficulty]|r The group uses {}'s difficulty settings{}.", name,
            best.size() > 1 ? " (picked at random between the tied choices)" : ""));
        RefreshGroup(group);
    }
}

class DynamicScalingDifficulty_World : public WorldScript
{
public:
    DynamicScalingDifficulty_World() : WorldScript("DynamicScalingDifficulty_World",
        { WORLDHOOK_ON_AFTER_CONFIG_LOAD, WORLDHOOK_ON_UPDATE }) { }

    void OnAfterConfigLoad(bool reload) override
    {
        LoadConfig();
        RegisterDifficultyChoices();
        if (reload)
            RefreshAll();
    }

    void OnUpdate(uint32 diff) override
    {
        _timer += diff;
        if (_timer < 5000)
            return;
        _timer = 0;
        if (!dcfg.enable)
            return;

        // votes that ran out of time
        time_t now = GameTime::GetGameTime().count();
        for (auto itr = votes.begin(); itr != votes.end();)
        {
            Group* group = sGroupMgr->GetGroupByGUID(itr->first);
            if (!group)
            {
                itr = votes.erase(itr);
                continue;
            }
            if (itr->second.open && now >= itr->second.endsAt)
                CloseVote(group, itr->second);
            ++itr;
        }
        // group averages follow members coming and going
        if (dcfg.groupMode == GroupMode::ServerPicks)
            RefreshAll();
    }

private:
    uint32 _timer = 0;
};

class DynamicScalingDifficulty_Player : public PlayerScript
{
public:
    DynamicScalingDifficulty_Player() : PlayerScript("DynamicScalingDifficulty_Player",
        { PLAYERHOOK_ON_LOGIN, PLAYERHOOK_ON_LOGOUT }) { }

    void OnPlayerLogin(Player* player) override
    {
        LoadPlayer(player);
        if (Group* group = player->GetGroup())
            RefreshGroup(group);
    }

    void OnPlayerLogout(Player* player) override
    {
        std::unique_lock guard(lock);
        players.erase(player->GetGUID().GetCounter());
    }
};

class DynamicScalingDifficulty_Group : public GroupScript
{
public:
    DynamicScalingDifficulty_Group() : GroupScript("DynamicScalingDifficulty_Group",
        { GROUPHOOK_ON_ADD_MEMBER, GROUPHOOK_ON_REMOVE_MEMBER, GROUPHOOK_ON_CHANGE_LEADER, GROUPHOOK_ON_DISBAND }) { }

    // bots follow the leader
    void OnChangeLeader(Group* group, ObjectGuid /*newLeaderGuid*/, ObjectGuid /*oldLeaderGuid*/) override
    {
        if (dcfg.enable)
            RefreshGroup(group);
    }

    void OnAddMember(Group* group, ObjectGuid /*guid*/) override { Changed(group); }

    void OnRemoveMember(Group* group, ObjectGuid guid, RemoveMethod /*method*/, ObjectGuid /*kicker*/, char const* /*reason*/) override
    {
        Changed(group);
        if (Player* left = ObjectAccessor::FindConnectedPlayer(guid))
            RefreshPlayer(left);
    }

    void OnDisband(Group* group) override
    {
        votes.erase(group->GetGUID().GetCounter());
        for (GroupReference* ref = group->GetFirstMember(); ref; ref = ref->next())
            if (Player* member = ref->GetSource())
                if (member->GetGroup() != group)
                    RefreshPlayer(member);
    }

private:
    void Changed(Group* group)
    {
        if (!dcfg.enable)
            return;
        if (dcfg.groupMode == GroupMode::Vote)
            OpenVote(group);
        else
            RefreshGroup(group);
    }
};

class DynamicScalingDifficulty_Unit : public UnitScript
{
public:
    DynamicScalingDifficulty_Unit() : UnitScript("DynamicScalingDifficulty_Unit", true,
        { UNITHOOK_MODIFY_MELEE_DAMAGE, UNITHOOK_MODIFY_SPELL_DAMAGE_TAKEN, UNITHOOK_MODIFY_PERIODIC_DAMAGE_AURAS_TICK }) { }

    void ModifyMeleeDamage(Unit* target, Unit* attacker, uint32& damage) override
    {
        Scale(target, attacker, damage, nullptr);
    }

    void ModifySpellDamageTaken(Unit* target, Unit* attacker, int32& damage, SpellInfo const* spellInfo) override
    {
        Scale(target, attacker, damage, spellInfo);
    }

    void ModifyPeriodicDamageAurasTick(Unit* target, Unit* attacker, uint32& damage, SpellInfo const* spellInfo) override
    {
        if (spellInfo && spellInfo->IsPositive())
            return;   // the core calls this for heals over time too
        Scale(target, attacker, damage, spellInfo);
    }
};

// Shorter leash: a creature fighting a player goes home once it is further from home than that player's leash
class DynamicScalingDifficulty_Creature : public AllCreatureScript
{
public:
    DynamicScalingDifficulty_Creature() : AllCreatureScript("DynamicScalingDifficulty_Creature") { }

    void OnAllCreatureUpdate(Creature* creature, uint32 diff) override
    {
        if (!dcfg.enable || !creature->IsInCombat() || creature->IsInEvadeMode() || !creature->IsAIEnabled)
            return;
        // the rest at most once a second per creature
        LeashTimer* timer = creature->CustomData.GetDefault<LeashTimer>("DynamicScalingDifficultyLeash");
        timer->elapsed += diff;
        if (timer->elapsed < 1000)
            return;
        timer->elapsed = 0;

        Map* map = creature->GetMap();
        if (!map || map->IsDungeon() || map->IsBattlegroundOrArena() || creature->isWorldBoss() ||
            creature->GetCharmerOrOwnerGUID().IsPlayer())
            return;
        Unit* victim = creature->GetVictim();
        Player* player = victim ? SettingsOwner(victim) : nullptr;
        if (!player)
            return;
        float leash = 0.0f;
        {
            std::shared_lock guard(lock);
            auto itr = players.find(player->GetGUID().GetCounter());
            if (itr == players.end())
                return;
            leash = itr->second.value[S_LEASH];
        }
        if (leash <= 0.0f || leash >= dcfg.world[S_LEASH])
            return;   // the core's own leash covers it
        // like the core: no leash while recently hit (kiting) or taunted
        if (creature->GetLastLeashExtensionTime() + creature->GetLeashTimer() > GameTime::GetGameTime().count() ||
            creature->HasTauntAura())
            return;
        if (!creature->IsInDist2d(&creature->GetHomePosition(), leash))
            creature->AI()->EnterEvadeMode();
    }

private:
    struct LeashTimer : public DataMap::Base
    {
        uint32 elapsed = 0;
    };
};

class DynamicScalingDifficulty_Command : public CommandScript
{
public:
    DynamicScalingDifficulty_Command() : CommandScript("DynamicScalingDifficulty_Command") { }

    ChatCommandTable GetCommands() const override
    {
        static ChatCommandTable commandTable =
        {
            { "temucraft difficulty",         HandleShow,    104401, Console::No },
            { "temucraft difficulty set",     HandleSet,     104402, Console::No },
            { "temucraft difficulty reset",   HandleReset,   104403, Console::No },
            { "temucraft difficulty vote",    HandleVote,    104404, Console::No },
            { "temucraft difficulty preview", HandlePreview, 104405, Console::No },
            { "temucraft difficulty reload",  HandleReload,  104420, Console::Yes },
        };
        return commandTable;
    }

    static bool Enabled(ChatHandler* handler)
    {
        if (!dcfg.enable)
            handler->SendSysMessage("Personal difficulty is off on this server (Temucraft.Difficulty.Enable).");
        return dcfg.enable;
    }

    static bool HandleShow(ChatHandler* handler)
    {
        Player* player = handler->GetPlayer();
        if (!player || !Enabled(handler))
            return true;
        char const* mode = dcfg.groupMode == GroupMode::Own ? "each player keeps their own" :
            dcfg.groupMode == GroupMode::Vote ? "the group votes for one member's settings" :
            dcfg.serverPicksDefaults ? "groups use the server's settings" : "groups use the average of their members";
        handler->PSendSysMessage("|cff66ccff[Difficulty]|r In effect now (groups: {}; saved per {}):", mode,
            dcfg.perAccount ? "account" : "character");
        ShowValues(handler, player, true);
        handler->SendSysMessage("Change one with .temucraft difficulty set <setting> <value>, or .temucraft difficulty reset [setting]. "
            "Damage, spelldamage and hp are rates (1 = normal); add .elite, .rare, .rareelite or .worldboss for those creatures.");
        return true;
    }

    static int32 FindSetting(std::string const& name)
    {
        for (uint8 s = 0; s < S_COUNT; ++s)
            if (SettingName(s) == name)
                return s;
        return -1;
    }

    static void Save(Player* player, uint8 s, float value, bool remove)
    {
        uint32 owner;
        {
            std::shared_lock guard(lock);
            auto itr = players.find(player->GetGUID().GetCounter());
            owner = dcfg.perAccount ? (itr != players.end() ? itr->second.account : 0) : player->GetGUID().GetCounter();
        }
        if (remove)
            CharacterDatabase.Execute("DELETE FROM `mod_temucraft_difficulty` WHERE `scope` = {} AND `owner` = {} AND `setting` = '{}'",
                dcfg.perAccount ? 1 : 0, owner, SettingName(s));
        else
            CharacterDatabase.Execute("REPLACE INTO `mod_temucraft_difficulty` (`scope`, `owner`, `setting`, `value`) VALUES ({}, {}, '{}', {})",
                dcfg.perAccount ? 1 : 0, owner, SettingName(s), value);
    }

    static void AfterChange(Player* player)
    {
        if (Group* group = player->GetGroup())
            RefreshGroup(group);
        else
            RefreshPlayer(player);
    }

    static bool HandleSet(ChatHandler* handler, std::string name, float value)
    {
        Player* player = handler->GetPlayer();
        if (!player || !Enabled(handler))
            return true;
        int32 s = FindSetting(name);
        if (s < 0)
        {
            handler->SendSysMessage("Unknown setting. Settings: aggro, leash, damage, spelldamage, hp (and damage.elite, "
                "hp.rare, spelldamage.worldboss ...).");
            return true;
        }
        Limits const& l = dcfg.limits[s];
        if (value < l.min || value > l.max)
        {
            handler->PSendSysMessage("{} must be between {} and {} on this server.", name, Format(s, l.min), Format(s, l.max));
            return true;
        }
        {
            std::unique_lock guard(lock);
            auto itr = players.find(player->GetGUID().GetCounter());
            if (itr == players.end())
                return true;
            itr->second.own[s] = value;
        }
        Save(player, s, value, false);
        AfterChange(player);
        handler->PSendSysMessage("|cff66ccff[Difficulty]|r {} is now {} for you.", name, Format(s, value));
        if (player->GetGroup() && dcfg.groupMode != GroupMode::Own)
            handler->SendSysMessage("In a group the group's choice applies (.temucraft difficulty shows what is in effect).");
        return true;
    }

    static bool HandleReset(ChatHandler* handler, Optional<std::string> name)
    {
        Player* player = handler->GetPlayer();
        if (!player || !Enabled(handler))
            return true;
        int32 only = name ? FindSetting(*name) : -1;
        if (name && only < 0)
        {
            handler->SendSysMessage("Unknown setting.");
            return true;
        }
        for (uint8 s = 0; s < S_COUNT; ++s)
        {
            if (only >= 0 && s != only)
                continue;
            {
                std::unique_lock guard(lock);
                auto itr = players.find(player->GetGUID().GetCounter());
                if (itr == players.end())
                    return true;
                itr->second.own[s] = UNSET;
            }
            Save(player, s, 0.0f, true);
        }
        AfterChange(player);
        handler->SendSysMessage("|cff66ccff[Difficulty]|r Back to the server's settings.");
        return true;
    }

    static bool HandleVote(ChatHandler* handler, std::string name)
    {
        Player* player = handler->GetPlayer();
        if (!player || !Enabled(handler))
            return true;
        if (DynamicScalingMgr::IsBot(player))
            return true;   // bots don't vote
        Group* group = player->GetGroup();
        if (dcfg.groupMode != GroupMode::Vote || !group)
        {
            handler->SendSysMessage("There is no difficulty vote: the server doesn't use group votes, or you are not in a group.");
            return true;
        }
        Player* choice = FindMember(player, name);
        if (!choice)
        {
            handler->SendSysMessage("No group member of that name (use a name from your group, or me).");
            return true;
        }
        GroupVote& vote = votes[group->GetGUID().GetCounter()];
        if (!vote.open)
        {
            // a new vote, started by this one
            vote.ballots.clear();
            vote.open = true;
            vote.endsAt = GameTime::GetGameTime().count() + dcfg.voteTimeout;
            AnnounceToGroup(group, Acore::StringFormat("|cff66ccff[Difficulty]|r {} started a new vote on the group's difficulty "
                "settings: .temucraft difficulty vote <name> (or me), ends in {} seconds.", player->GetName(), dcfg.voteTimeout));
        }
        vote.ballots[player->GetGUID().GetCounter()] = choice->GetGUID().GetCounter();
        AnnounceToGroup(group, Acore::StringFormat("|cff66ccff[Difficulty]|r {} votes for {}'s settings.", player->GetName(),
            choice->GetName()));
        std::vector<Player*> members = RealMembers(group);
        if (std::all_of(members.begin(), members.end(), [&](Player* m) { return vote.ballots.count(m->GetGUID().GetCounter()); }))
            CloseVote(group, vote);
        return true;
    }

    static bool HandlePreview(ChatHandler* handler, std::string name)
    {
        Player* player = handler->GetPlayer();
        if (!player || !Enabled(handler))
            return true;
        Player* subject = FindMember(player, name);
        if (!subject)
        {
            handler->SendSysMessage("No group member of that name (use a name from your group, or me).");
            return true;
        }
        handler->PSendSysMessage("|cff66ccff[Difficulty]|r {}'s own settings (1 = normal; above 1 harder for damage, "
            "spelldamage, hp and aggro, a shorter leash is easier):", subject->GetName());
        ShowValues(handler, subject, false);
        return true;
    }

    static bool HandleReload(ChatHandler* handler)
    {
        LoadConfig();
        RefreshAll();
        handler->SendSysMessage("Personal difficulty settings reloaded from the config.");
        return true;
    }
};

namespace
{
    // The personal difficulty in the Temucraft Settings window (mod-temucraft-player-settings, Scaling and
    // difficulty): one slider per setting, inside the server's limits, the same as .temucraft difficulty set / reset.
    // Registered again on every config load (the limits can change). Without that module nobody reads it.
    void RegisterDifficultyChoices()
    {
        char const* const rankLabel[5] = { "Normal creatures", "Elite creatures", "Rare creatures", "Rare elite creatures", "World bosses" };
        std::string groupNote = dcfg.groupMode == GroupMode::Own ? "" : " In a group the group's choice applies.";
        for (uint8 s = 0; s < S_COUNT; ++s)
        {
            TemucraftChoice c;
            c.id = "difficulty." + SettingName(s);
            c.category = "scaling";
            c.type = TemucraftChoiceType::Number;
            c.since = 1;
            c.permission = 104402;   // .temucraft difficulty set
            if (s == S_AGGRO)
            {
                c.group = "Personal difficulty";
                c.order = 10;
                c.label = "Creature aggro range";
                c.tip = "How far creatures notice you (1 = the server's normal range).";
            }
            else if (s == S_LEASH)
            {
                c.group = "Personal difficulty";
                c.order = 11;
                c.label = "How far creatures chase you (yards)";
                c.tip = "A creature fighting you goes home once it is this far from home. Only shorter than the server's distance works.";
            }
            else
            {
                uint8 rank = (s - S_DAMAGE) % 5;
                c.order = 20 + s;
                c.label = rankLabel[rank];
                if (s < S_SPELL)
                {
                    c.group = "Damage creatures deal to you";
                    c.tip = "Weapon damage of these creatures to you and your pet (1 = normal).";
                }
                else if (s < S_HP)
                {
                    c.group = "Spell damage creatures deal to you";
                    c.tip = "Spell damage of these creatures to you and your pet (1 = normal).";
                }
                else
                {
                    c.group = "Creature health";
                    c.tip = "How long these creatures last against you and your pet (1 = normal).";
                }
            }
            c.tip += groupNote;
            Limits const& l = dcfg.limits[s];
            c.min = l.min;
            c.max = l.max;
            c.step = s == S_LEASH ? 1.0f : 0.05f;
            c.shown = [](Player* player) { return dcfg.enable && !DynamicScalingMgr::IsBot(player); };
            c.changeable = [s](Player*) { return dcfg.limits[s].min < dcfg.limits[s].max; };
            c.get = [s](Player* player)
            {
                std::shared_lock guard(lock);
                auto itr = players.find(player->GetGUID().GetCounter());
                return itr != players.end() ? OwnValue(itr->second, s) : dcfg.limits[s].def;
            };
            c.defaultValue = [s](Player*) { return dcfg.limits[s].def; };
            c.source = [s](Player* player)
            {
                std::shared_lock guard(lock);
                auto itr = players.find(player->GetGUID().GetCounter());
                if (itr == players.end() || itr->second.own[s] == UNSET)
                    return std::string("server");
                return std::string(dcfg.perAccount ? "account" : "character");
            };
            c.set = [s](Player* player, float value)
            {
                {
                    std::unique_lock guard(lock);
                    auto itr = players.find(player->GetGUID().GetCounter());
                    if (itr == players.end())
                        return std::string("Personal difficulty is not loaded for you yet.");
                    itr->second.own[s] = value;
                }
                DynamicScalingDifficulty_Command::Save(player, s, value, false);
                DynamicScalingDifficulty_Command::AfterChange(player);
                return std::string();
            };
            c.reset = [s](Player* player)
            {
                if (!player->GetSession()->HasPermission(104403))   // .temucraft difficulty reset
                    return std::string("You may not reset this one.");
                {
                    std::unique_lock guard(lock);
                    auto itr = players.find(player->GetGUID().GetCounter());
                    if (itr == players.end())
                        return std::string("Personal difficulty is not loaded for you yet.");
                    itr->second.own[s] = UNSET;
                }
                DynamicScalingDifficulty_Command::Save(player, s, 0.0f, true);
                DynamicScalingDifficulty_Command::AfterChange(player);
                return std::string();
            };
            TemucraftRegisterChoice(std::move(c));
        }
    }
}

void AddDynamicScalingDifficultyScripts()
{
    new DynamicScalingDifficulty_World();
    new DynamicScalingDifficulty_Player();
    new DynamicScalingDifficulty_Group();
    new DynamicScalingDifficulty_Unit();
    new DynamicScalingDifficulty_Creature();
    new DynamicScalingDifficulty_Command();
}
