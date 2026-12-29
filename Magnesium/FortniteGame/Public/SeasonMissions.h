#pragma once

#include <array>

// The missions of season 10 that have a prestige set, from responses/quests.json in the backend. The names are
// lower case, because the game writes some of them differently.
struct FSeasonMission
{
    std::array<const char*, 7> Standard;
    std::array<const char*, 7> Prestige;
};

inline const FSeasonMission GSeasonMissions[] =
    {
        { // MissionBundle_S10_01A
            { "quest_br_visit_durrrstoneheaddino",
              "quest_br_damage_passenger_vehicle",
              "quest_br_destroy_sign_wearingdrift",
              "quest_br_use_zipline_differentmatches",
              "quest_br_interact_chests_locations_different",
              "quest_br_visit_lazylagoonluckylanding_singlematch",
              "quest_br_trickpoint_vehicle" },
            { "quest_br_visit_durrrstoneheaddino_prestige",
              "quest_br_eliminate_passenger_vehicle_prestige",
              "quest_br_destroy_sign_singlematch_wearingdrift_prestige",
              "quest_br_damage_zipline_prestige",
              "quest_br_eliminate_different_named_locations_prestige",
              "quest_br_visit_namedlocations_singlematch_prestige",
              "quest_br_trickpoint_vehicle_prestige" }
        },
        { // MissionBundle_S10_01B
            { "quest_br_playmatches_minimumoneelim_teamrumble",
              "quest_br_winmatches_teamrumble",
              "quest_br_assist_teammates_teamrumble",
              "quest_br_build_structures_teamrumble_rustlord",
              "quest_br_damage_opponents_singlematch_teamrumble",
              "quest_br_eliminate_5m_teamrumble",
              "quest_br_search_supplydrops_teamrumble" },
            { "quest_br_eliminations_teamrumble_singlematch",
              "quest_br_eliminate_100m_teamrumble",
              "quest_br_assist_teammates_singlematch_teamrumble",
              "quest_br_damage_uniqueopponents_teamrumble",
              "quest_br_interact_chests_teamrumble_rustlord",
              "quest_br_damage_headshot_teamrumble",
              "quest_br_search_supplydrops_singlematch_teamrumble" }
        },
        { // MissionBundle_S10_02
            { "quest_br_damage_smg",
              "quest_br_spray_fountain_junkyardcrane_vendingmachine",
              "quest_br_spray_gasstations_different",
              "quest_br_interact_spraycans",
              "quest_br_damage_structure_minigun",
              "quest_br_eliminate_15m_smg",
              "quest_br_interact_chests_location_tiltedtowers" },
            { "quest_br_eliminate_weapon_smg_singlematch",
              "quest_br_interact_chests_windowedcontainers",
              "quest_br_sprayvehicles_differentlocation",
              "quest_br_visit_graffitibillboards",
              "quest_br_damage_minigun_prestige",
              "quest_br_eliminate_5m_smg",
              "quest_br_eliminate_location_tiltedtowers_graffitiremix" }
        },
        { // MissionBundle_S10_03
            { "quest_br_s10_worldscollide_001",
              "quest_br_s10_worldscollide_002",
              "quest_br_s10_worldscollide_003",
              "quest_br_s10_worldscollide_004",
              "quest_br_s10_worldscollide_005",
              "quest_br_s10_worldscollide_006",
              "quest_br_s10_worldscollide_007" },
            { "quest_br_s10_worldscollide_008",
              "quest_br_s10_worldscollide_009",
              "quest_br_s10_worldscollide_010",
              "quest_br_s10_worldscollide_011",
              "quest_br_s10_worldscollide_012",
              "quest_br_s10_worldscollide_013",
              "quest_br_s10_worldscollide_014" }
        },
        { // MissionBundle_S10_04
            { "quest_br_search_afterlanding",
              "quest_br_land_hotspot",
              "quest_br_damage_afterlaunchpad",
              "quest_br_search_withintimer_01",
              "quest_br_loot_legendary",
              "quest_br_search_supplydrop_afterlanding",
              "quest_br_damageopponents_hotspot" },
            { "quest_br_search_chestammo_afterjumping",
              "quest_br_destroy_superdingo_afterjumping",
              "quest_br_eliminate_afterlaunchpad",
              "quest_br_search_withintimer_02",
              "quest_br_collect_legendary",
              "quest_br_harvest_afterjumping",
              "quest_br_eliminate_hotspot" }
        },
        { // MissionBundle_S10_05
            { "quest_s10_w05_q01",
              "quest_s10_w05_q02",
              "quest_s10_w05_q03",
              "quest_s10_w05_q04",
              "quest_s10_w05_q05",
              "quest_s10_w05_q06",
              "quest_s10_w05_q07" },
            { "quest_s10_w05_q08",
              "quest_s10_w05_q09",
              "quest_s10_w05_q10",
              "quest_s10_w05_q11",
              "quest_s10_w05_q12",
              "quest_s10_w05_q13",
              "quest_s10_w05_q14" }
        },
        { // MissionBundle_S10_06
            { "quest_s10_w006_q01",
              "quest_s10_w006_q02",
              "quest_s10_w006_q05",
              "quest_s10_w006_q03",
              "quest_s10_w006_q06",
              "quest_s10_w006_q12",
              "quest_s10_w006_q07" },
            { "quest_s10_w006_q08",
              "quest_s10_w006_q09",
              "quest_s10_w006_q10",
              "quest_s10_w006_q11",
              "quest_s10_w006_q13",
              "quest_s10_w006_q14",
              "quest_s10_w006_q04" }
        },
        { // MissionBundle_S10_07
            { "quest_s10_w07_q01",
              "quest_s10_w07_q02",
              "quest_s10_w07_q03",
              "quest_s10_w07_q04",
              "quest_s10_w07_q05",
              "quest_s10_w07_q06",
              "quest_s10_w07_q07" },
            { "quest_s10_w07_q08",
              "quest_s10_w07_q09",
              "quest_s10_w07_q10",
              "quest_s10_w07_q11",
              "quest_s10_w07_q12",
              "quest_s10_w07_q13",
              "quest_s10_w07_q14" }
        },
        { // MissionBundle_S10_08
            { "quest_s10_w008_q08",
              "quest_s10_w008_q02",
              "quest_s10_w008_q10",
              "quest_s10_w008_q04",
              "quest_s10_w008_q05",
              "quest_s10_w008_q13",
              "quest_s10_w008_q07" },
            { "quest_s10_w008_q01",
              "quest_s10_w008_q09",
              "quest_s10_w008_q03",
              "quest_s10_w008_q11",
              "quest_s10_w008_q12",
              "quest_s10_w008_q06",
              "quest_s10_w008_q14" }
        },
        { // MissionBundle_S10_09
            { "quest_s10_w009_q01",
              "quest_s10_w009_q02",
              "quest_s10_w009_q03",
              "quest_s10_w009_q04",
              "quest_s10_w009_q05",
              "quest_s10_w009_q06",
              "quest_s10_w009_q07" },
            { "quest_s10_w009_q08",
              "quest_s10_w009_q09",
              "quest_s10_w009_q10",
              "quest_s10_w009_q11",
              "quest_s10_w009_q12",
              "quest_s10_w009_q13",
              "quest_s10_w009_q14" }
        }
    };
