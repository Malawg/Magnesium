#include "pch.h"
#include "../Public/FortQuestManager.h"
#include "../Public/FortGameMode.h"
#include "../Public/FortPlayerControllerAthena.h"
#include "../Public/SeasonMissions.h"
#include "../Public/BuildingSMActor.h"
#include "../Public/FortKismetLibrary.h"
#include "../Public/FortWeapon.h"
#include "../Public/FortInventory.h"
#include "../../Engine/Public/NetDriver.h"
#include "../../Erbium/Public/GUI.h"
#include "../../Erbium/Public/QuestCondition.h"
#include "../../Erbium/Public/QuestReporter.h"
#include "../../Erbium/Support/Public/FaultGuard.h"
#include <cmath>
#include <algorithm>
#include <bitset>
#include <memory>
#include <random>
#include <unordered_set>

namespace
{
    // Reads an object that may be gone. Asking Windows first whether the memory is there (SDK::MemReadable)
    // is slow, and every event asks for dozens of objects.
    bool ReadQuestObject(const UObject* Object, int32& ObjectIndex, const UClass*& ObjectClass)
    {
        bool bRead = false;
        ++GGuardedNativeCallDepth;
        __try
        {
            ObjectIndex = *(const volatile int32*)&Object->Index;
            ObjectClass = *(const UClass* const volatile*)&Object->Class;
            bRead = true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
        --GGuardedNativeCallDepth;
        return bRead;
    }

    bool IsLiveQuestObject(const UObject* Object)
    {
        auto MutableObject = const_cast<UObject*>(Object);
        int32 ObjectIndex = -1, ClassIndex = -1;
        const UClass* ObjectClass = nullptr;
        const UClass* ClassOfClass = nullptr;
        if (!MutableObject || !ReadQuestObject(MutableObject, ObjectIndex, ObjectClass))
            return false;

        if (ObjectIndex < 0 || ObjectIndex >= TUObjectArray::Num())
            return false;

        auto Item = TUObjectArray::GetItemByIndex(ObjectIndex);
        constexpr int32 InvalidObjectFlags = 0x20;
        return Item && Item->GetObject() == MutableObject &&
            !(Item->GetFlags() & InvalidObjectFlags) && ObjectClass &&
            ReadQuestObject((const UObject*)ObjectClass, ClassIndex, ClassOfClass);
    }

    bool IsQuestStatDispatchReady(AActor* PlayerController, long long StatEvent, bool bLogFailure)
    {
        if (!IsLiveQuestObject(PlayerController))
            return false;

        auto FortPC = PlayerController->Cast<AFortPlayerControllerAthena>();
        if (!FortPC)
            return false;

        if (FortPC->HasStatManager() && !IsLiveQuestObject(FortPC->StatManager))
        {
            if (bLogFailure)
            {
                SDK::DbgLog("[QuestManager] skipped stat event=%lld controller=%p: "
                    "native StatManager unavailable\n", StatEvent, (void*)FortPC);
            }
            return false;
        }

        return true;
    }

    // Empty for bots, which have no connection.
    std::string GetQuestPlayerName(AFortPlayerControllerAthena* PlayerController)
    {
        auto World = UWorld::GetWorld();
        auto Driver = World ? (UNetDriver*)World->NetDriver : nullptr;
        if (!Driver)
            return {};

        for (auto& Connection : Driver->ClientConnections)
        {
            if (Connection && Connection->PlayerController == PlayerController)
                return GUI::GetPlayerNameGameThread(PlayerController->PlayerState, Connection);
        }

        return {};
    }

    bool IsObjectiveFinished(UFortQuestObjectiveInfo* Objective)
    {
        return IsLiveQuestObject(Objective) && Objective->AchievedCount >= Objective->RequiredCount;
    }

    // Some quests need only a few of their objectives, such as visiting 3 out of 10 places.
    int GetNeededObjectives(UFortQuestItem* Quest)
    {
        const int Total = Quest->Objectives.Num();
        auto QuestDefinition = Quest->ItemDefinition;
        return QuestDefinition->HasObjectiveCompletionCount() && QuestDefinition->ObjectiveCompletionCount > 0
            ? (std::min)(Total, (int)QuestDefinition->ObjectiveCompletionCount) : Total;
    }

    bool IsQuestFinished(UFortQuestItem* Quest)
    {
        if (Quest->HasCompletedQuest())
            return true;

        int Finished = 0;
        for (auto& Objective : Quest->Objectives)
            Finished += IsObjectiveFinished(Objective);
        return Finished > 0 && Finished >= GetNeededObjectives(Quest);
    }

    // Prestige challenges count once all standard ones of their mission are finished. The backend saves a match
    // when it is over, so a set that is finished during a match opens the next one after it.
    // Empty until the player's challenges have arrived. With what each one waits for, for the log.
    std::unordered_map<UFortQuestManager*, std::unordered_map<std::string, std::string>> GLockedQuests;

    std::string GetQuestName(UFortQuestItemDefinition* QuestDefinition)
    {
        std::string Name = QuestDefinition->Name.ToString().c_str();
        std::transform(Name.begin(), Name.end(), Name.begin(), [](unsigned char Letter) { return (char)std::tolower(Letter); });
        return Name;
    }

    void FindLockedQuests(UFortQuestManager* QuestManager)
    {
        if (QuestManager->CurrentQuests.Num() <= 0 || GLockedQuests.contains(QuestManager))
            return;

        std::unordered_set<std::string> Unfinished;
        for (auto Quest : QuestManager->CurrentQuests)
        {
            if (IsLiveQuestObject(Quest) && IsLiveQuestObject(Quest->ItemDefinition) && !IsQuestFinished(Quest))
                Unfinished.insert(GetQuestName(Quest->ItemDefinition));
        }

        auto& Locked = GLockedQuests[QuestManager];
        for (const auto& Mission : GSeasonMissions)
        {
            std::string Missing;
            for (const char* Name : Mission.Standard)
            {
                if (Unfinished.contains(Name))
                    Missing += (Missing.empty() ? "" : ", ") + std::string(Name);
            }
            if (Missing.empty())
                continue;

            for (const char* Name : Mission.Prestige)
                Locked[Name] = Missing;
        }
    }

    bool IsQuestLocked(UFortQuestManager* QuestManager, UFortQuestItemDefinition* QuestDefinition)
    {
        const auto Found = GLockedQuests.find(QuestManager);
        if (Found == GLockedQuests.end() || Found->second.empty())
            return false;

        const std::string Name = GetQuestName(QuestDefinition);
        const auto Locked = Found->second.find(Name);
        if (Locked == Found->second.end())
            return false;

        // Once for each challenge.
        if (!Locked->second.empty())
        {
            QuestReporter::Log(Name + " doesn't count yet, because these standard challenges of its mission aren't finished: " +
                Locked->second);
            Locked->second.clear();
        }
        return true;
    }

    // How often a challenge got further, to tell in the log whether an event was of use.
    int GProgressCount = 0;

    // A row of a challenge table without searching the whole table every time, which has thousands of rows.
    // Only the row's place is kept, and it is checked again, because hotfixes can change the table.
    FFortQuestObjectiveStatTableRow* FindStatRow(const FDataTableRowHandle& Handle)
    {
        struct FPlace
        {
            int32 Index = -1;
            ULONGLONG NextSearchMs = 0;
        };
        static std::unordered_map<UDataTable*, std::unordered_map<uint64, FPlace>> Places;

        if (!Handle.DataTable || !Handle.RowName.IsValid())
            return nullptr;

        auto& Rows = Handle.DataTable->RowMap;
        const auto IsRow = [&](int32 Index)
            {
                return Index >= 0 && Index < Rows.NumAllocated() && Rows.IsValidIndex(Index) &&
                    Rows.Elements[Index].Key() == Handle.RowName;
            };

        const uint64 NameKey = ((uint64)(uint32)Handle.RowName.ComparisonIndex << 32) |
            (VersionInfo.FortniteVersion >= 20.00 ? 0u : (uint32)Handle.RowName.Number);
        auto& Place = Places[Handle.DataTable][NameKey];
        if (!IsRow(Place.Index))
        {
            // A row that isn't there was searched again for every event.
            const ULONGLONG Now = GetTickCount64();
            if (Now < Place.NextSearchMs)
                return nullptr;

            Place.Index = -1;
            Place.NextSearchMs = Now + 30000;
            for (int32 Index = 0; Index < Rows.NumAllocated(); Index++)
            {
                if (IsRow(Index))
                {
                    Place = { Index, 0 };
                    break;
                }
            }
        }

        return Place.Index < 0 ? nullptr : (FFortQuestObjectiveStatTableRow*)Rows.Elements[Place.Index].Value();
    }

    // Whether a challenge can react to a kind of event at all. Most can't, and the full check of a
    // challenge is slow: with a few hundred of them, every hit or pickup held up the server.
    bool CanUseStatEvent(UFortQuestItemDefinition* QuestDefinition, long long StatEvent)
    {
        struct FEvents
        {
            FName Quest;
            std::bitset<256> Types;
        };
        static std::unordered_map<UFortQuestItemDefinition*, FEvents> Known;

        if (StatEvent < 0 || StatEvent > 255)
            return true;

        const auto Found = Known.find(QuestDefinition);
        if (Found != Known.end() && Found->second.Quest == QuestDefinition->Name)
            return Found->second.Types.test((size_t)StatEvent);

        if (!IsLiveQuestObject(QuestDefinition))
            return false;

        FEvents Events{ QuestDefinition->Name };
        for (int i = 0; i < QuestDefinition->Objectives.Num(); i++)
        {
            auto& Objective = QuestDefinition->Objectives.Get(i, FFortMcpQuestObjectiveInfo::Size());

            if (Objective.ObjectiveStatHandle.RowName.IsValid() &&
                IsLiveQuestObject(Objective.ObjectiveStatHandle.DataTable))
            {
                const auto Row = FindStatRow(Objective.ObjectiveStatHandle);
                if (!Row)
                    return true; // may still be added by a hotfix, so don't remember it

                Events.Types.set(Row->Type);
            }
            else if (FFortMcpQuestObjectiveInfo::HasInlineObjectiveStats())
            {
                for (int j = 0; j < Objective.InlineObjectiveStats.Num(); j++)
                    Events.Types.set(Objective.InlineObjectiveStats.Get(j, FFortQuestObjectiveStat::Size()).Type);
            }
        }

        const bool bCanUse = Events.Types.test((size_t)StatEvent);
        Known.insert_or_assign(QuestDefinition, Events);
        return bCanUse;
    }

    FGameplayTag MakeTag(const wchar_t* Name)
    {
        return FGameplayTag(FName(Name));
    }

    // The game's own list of named places never loads on a server made from the player's files, because
    // those don't say where the places are. But the map also lists its buildings, each with its
    // position and the places it is in. So a player is where the nearest building is.
    struct FPlaceTag
    {
        FGameplayTag Tag;
        bool bBiome = false;
        double MaxDistance = 0; // from the building
    };

    struct FBuildingSpot
    {
        double X = 0, Y = 0;
        std::vector<FPlaceTag> Places; // empty between places
    };

    std::vector<FBuildingSpot> GSpots;
    const UWorld* GSpotsWorld = nullptr;

    void ReadSpots(UWorld* World)
    {
        GSpots.clear();
        GSpotsWorld = World;

        auto Settings = World && World->PersistentLevel && World->PersistentLevel->HasWorldSettings()
            ? World->PersistentLevel->WorldSettings : nullptr;
        auto FortSettings = IsLiveQuestObject(Settings) ? Settings->Cast<AFortWorldSettings>() : nullptr;
        if (!FortSettings || !FortSettings->HasBuildingFoundationStreamingData() ||
            !FBuildingFoundationStreamingData::HasFoundationLocation() ||
            !FBuildingFoundationStreamingData::HasGameplayTags())
            return;

        int Named = 0;
        auto& Buildings = FortSettings->BuildingFoundationStreamingData;
        for (int32 i = 0; i < Buildings.Num(); i++)
        {
            auto& Building = Buildings.Get(i, FBuildingFoundationStreamingData::Size());
            const FVector Location = Building.FoundationLocation;
            auto& Tags = Building.GameplayTags;

            FBuildingSpot Spot{ (double)Location.X, (double)Location.Y };
            for (int32 j = 0; j < Tags.GameplayTags.Num(); j++)
            {
                auto& Tag = Tags.GameplayTags.Get(j, FGameplayTag::Size());
                const std::string Name = Tag.TagName.ToString().c_str();

                // Named places are about 100 to 200 m wide, landmarks are smaller, and biomes have no gaps.
                const bool bBiome = Name.find(".Biome.") != std::string::npos;
                const double MaxDistance = bBiome ? 20000.0
                    : Name.find(".POI.") != std::string::npos ? 7000.0 : 4000.0;
                Spot.Places.push_back({ Tag, bBiome, MaxDistance });
            }

            Named += !Spot.Places.empty();
            GSpots.push_back(std::move(Spot));
        }

        if (!Named)
            GSpots.clear();

        QuestReporter::Log("The map names the places of " + std::to_string(Named) + " of its " +
            std::to_string(Buildings.Num()) + " buildings");
    }

    // Landmarks such as the telescopes aren't in that list, so they are found by what stands there. Where that
    // was on the map of 10.40 is written down too, for props that the server doesn't have.
    struct FLandmarkKind
    {
        const wchar_t* Tag; // with a number behind it if Count isn't 0
        int Count;
        double Radius;
        std::vector<const wchar_t*> Props;
        const char* Building = nullptr; // or a building, by part of its level's name
        std::vector<const char*> Levels = {}; // only props in these levels, empty for all
        std::vector<FVector> Positions = {}; // fixed places on the map
        const char* PropName = nullptr; // only props with this in their own name
    };

    struct FLandmark
    {
        double X = 0, Y = 0, Z = 0, Radius = 0;
        FGameplayTag Tag;
    };

    std::vector<FLandmark> GLandmarks;

    const std::vector<FLandmarkKind>& GetLandmarkKinds()
    {
#define PROP_CLASS(Folder, Name) L"/Game/" Folder "/" Name "." Name "_C"
        static const std::vector<FLandmarkKind> Kinds =
        {
            { L"Athena.Location.Quest.Telescope", 9, 1600,
                { PROP_CLASS("Building/ActorBlueprints/Prop", "Shelters_Telescope01") }, nullptr, {},
                { FVector(-44404, -55604, 7648),
                  FVector(-50884, 38100, 5056),
                  FVector(-28144, -80988, 8432),
                  FVector(-8972, -39040, 2892),
                  FVector(-40408, -23040, 4612),
                  FVector(5416, -51228, 5552),
                  FVector(36180, -18393, 6429) } },
            { L"Athena.Location.Quest.Dance.Forbidden", 15, 2000,
                { PROP_CLASS("Athena/Environments/Blueprints", "Prop_Sign_NoDancing") } },
            { L"Athena.Location.Meta.GasStation", 10, 2500,
                { PROP_CLASS("Athena/BuildingActors/Props/Building/ActorBlueprints/Containers", "Athena_Prop_Commerce_GasPump_03"),
                  PROP_CLASS("Athena/BuildingActors/Props/Building/ActorBlueprints/Containers", "Athena_Prop_Commerce_GasPump_04") } },
            // Southwest of Salty Springs (three next to each other), Shifty Shafts and the race track.
            // The same one stands at a building in the snow, which the game doesn't count.
            { L"Athena.Location.Meta.GraffitiBillboard", 3, 2200,
                { PROP_CLASS("Building/ActorBlueprints/Prop", "IND_Billboard_02") }, nullptr,
                { "Sublevel_X1Y2", "Athena_POI_Mine_001", "Athena_POI_RaceTrack_001" },
                { FVector(-12800, -32000, 1152),
                  FVector(1024, -65280, 1152),
                  FVector(9472, 68096, 1536) } },
            // Loot Lake, the snow and the jungle.
            { L"Athena.Quests.Location.StoneHead", 0, 2000,
                { PROP_CLASS("Building/ActorBlueprints/Prop", "Prop_HeadRock") }, nullptr, {},
                { FVector(61952, -26624, -768),
                  FVector(15650, -89243, 4055),
                  FVector(92069, -26649, -1173),
                  FVector(97000, -23200, -300),
                  FVector(104473, -22656, 200) } },
            { L"Athena.Quests.Location.GiantFace.Jungle", 0, 2000,
                { PROP_CLASS("Building/ActorBlueprints/Prop", "Prop_HeadRock") }, nullptr,
                { "Sublevel_X4Y2", "Sublevel_X4Y3" },
                { FVector(92069, -26649, -1173),
                  FVector(97000, -23200, -300),
                  FVector(104473, -22656, 200) } },
            // The cube in the desert.
            { L"Athena.Location.Quest.Visit.Kevin.EntryMemorial", 0, 1500, {}, nullptr, {},
                { FVector(-42196, 31618, 3080) } },
            // The one in Loot Lake is in the lake's own map, next to the same sign as in the desert.
            { L"Athena.Location.Quest.Visit.Kevin.ExitMemorial", 0, 1200,
                { PROP_CLASS("Building/ActorBlueprints/Prop", "Prop_Sign_NatureSign_01") }, nullptr,
                { "Athena_POI_Lake_004" }, { FVector(59387, -49133, -930) } },
            // The middle of the eight trees, on the mountain south of Pleasant Park.
            { L"Athena.Location.Quest.Hilltop.CircleofTrees", 0, 1500, {}, nullptr, {},
                { FVector(56028, -89725, 11100) } },
            { L"Athena.Location.Quest.Land.Bulleye", 3, 1800,
                { PROP_CLASS("Athena/Items/QuestInteractables/BullsEye", "Athena_BullsEye"),
                  PROP_CLASS("Athena/Items/QuestInteractables/BullsEye", "Athena_BullsEye_1"),
                  PROP_CLASS("Athena/Items/QuestInteractables/BullsEye", "Athena_BullsEye_2"),
                  PROP_CLASS("Athena/Items/QuestInteractables/BullsEye", "Athena_BullsEye_3") }, nullptr, {},
                { FVector(20288, -95644, 852),
                  FVector(-36688, -107332, 8160),
                  FVector(-60960, 14700, 4572) } },
            { L"Athena.Location.Quest.Visit.Generic.02", 0, 2000,
                { PROP_CLASS("Athena/Items/QuestInteractables/BigPiano", "Prop_Quest_FullPiano") }, nullptr, {},
                { FVector(41384, 91694, 2681) } },
            { L"Athena.Location.Quest.GiantSeat", 0, 1200, {}, "Athena_3x3_PBW_Chair", {},
                { FVector(-31744, -65024, 2304) } },
            { L"Athena.Location.Quest.BatStatue", 0, 1000,
                { PROP_CLASS("Building/ActorBlueprints/Transylvania/Props", "BP_TRV_GothicRuins_Statue_02") }, nullptr, {},
                { FVector(111096, -118400, 2897),
                  FVector(107776, -101632, 9224) } },
            { L"Athena.Quests.Location.DJBooth", 0, 800,
                { PROP_CLASS("Building/ActorBlueprints/Prop", "Stage_DJ_Booth") } },
            // The pool of the motel on the floating island, and the island around it.
            { L"Athena.Quests.Location.FloatingPool", 0, 1500,
                { PROP_CLASS("Building/ActorBlueprints/Prop", "Recreation_Pool_DivingBoard01") }, nullptr,
                { "LakeIsland_004" }, { FVector(-28447, 20223, 11904) } },
            { L"Athena.Location.POI.Island", 0, 5000,
                { PROP_CLASS("Building/ActorBlueprints/Prop", "Recreation_Pool_DivingBoard01") }, nullptr,
                { "LakeIsland_004" }, { FVector(-28447, 20223, 11904) } },
            // The windows are sprayed on. The same prop makes other graffiti, which has another name.
            { L"Athena.Quests.Location.WindowedContainer", 0, 700,
                { PROP_CLASS("Athena/Cosmetics/Sprays", "BP_Decal_SprayDecorator") }, nullptr, {},
                { FVector(31248, -3740, 2072),
                  FVector(51438, 42255, 2215),
                  FVector(-46049, -41882, -621),
                  FVector(58405, 31499, 2090),
                  FVector(57630, 35627, 2860) },
                "_Window" },
            { L"Athena.Quests.Location.Dinosaurs", 0, 3000,
                { PROP_CLASS("Building/ActorBlueprints/Arid/Props/Dinosaur_Park", "Prop_Dino_Brontosaurus_Athena"),
                  PROP_CLASS("Building/ActorBlueprints/Arid/Props/Dinosaur_Park", "Prop_Dino_TRex_Athena"),
                  PROP_CLASS("Building/ActorBlueprints/Arid/Props/Dinosaur_Park", "Prop_Dino_Triceratops_Athena") }, nullptr, {},
                { FVector(-56840, 52900, 1146) } },
            // Another head is on the floating island.
            { L"Athena.Quests.Location.DurrrBurgerHead.Mountaintop", 0, 3000,
                { PROP_CLASS("Building/ActorBlueprints/Prop", "Sign_Durrr_Big_Top") }, nullptr,
                { "Sublevel_X4Y2" }, { FVector(89168, -59456, 3872) } },
            { L"Athena.Location.POI.Meteor", 0, 5000, {}, "Athena_POI_Meteor_S10", {},
                { FVector(15872, 7168, 9216) } },
        };
#undef PROP_CLASS
        return Kinds;
    }

    bool IsInLevel(const AActor* Actor, const std::vector<const char*>& Levels)
    {
        if (Levels.empty())
            return true;

        // The level's own name is always PersistentLevel, the map around it has the name.
        for (const UObject* Outer = Actor->Outer; Outer; Outer = Outer->Outer)
        {
            const std::string Name = Outer->Name.ToString().c_str();
            for (const auto Level : Levels)
            {
                if (Name.find(Level) != std::string::npos)
                    return true;
            }
        }
        return false;
    }

    void ReadLandmarks(UWorld* World)
    {
        GLandmarks.clear();

        std::string Found;
        for (const auto& Kind : GetLandmarkKinds())
        {
            std::vector<FVector> Locations = Kind.Positions;
            const auto AddAll = [&](const UClass* Class, const char* Building)
                {
                    if (!Class)
                        return;

                    // The game fills in a list that it is given. It doesn't return one.
                    TArray<AActor*> Actors;
                    Utils::GetAll(Class, Actors);
                    for (int32 i = 0; i < Actors.Num(); i++)
                    {
                        auto Actor = Actors[i];
                        if (!IsLiveQuestObject(Actor) || !IsInLevel(Actor, Kind.Levels))
                            continue;
                        if (Kind.PropName &&
                            std::string(Actor->Name.ToString().c_str()).find(Kind.PropName) == std::string::npos)
                            continue;

                        if (Building)
                        {
                            bool bIsBuilding = false;
                            auto Foundation = (ABuildingFoundation*)Actor;
                            if (Foundation->HasAdditionalWorlds())
                            {
                                auto& Worlds = Foundation->AdditionalWorlds;
                                for (int32 j = 0; j < Worlds.Num() && !bIsBuilding; j++)
                                    bIsBuilding = std::string(Worlds.Get(j, FSoftObjectPtr::Size())
                                        .ObjectID.AssetPathName.ToString().c_str()).find(Building) != std::string::npos;
                            }
                            if (!bIsBuilding)
                                continue;
                        }
                        Locations.push_back(Actor->K2_GetActorLocation());
                    }
                    Actors.Free();
                };

            for (const auto Prop : Kind.Props)
                AddAll(FindObject<UClass>(Prop), nullptr);
            if (Kind.Building)
                AddAll(ABuildingFoundation::StaticClass(), Kind.Building);

            // The known ones first and the rest in order, so that a landmark keeps its number in the next match.
            std::sort(Locations.begin() + Kind.Positions.size(), Locations.end(), [](const FVector& A, const FVector& B)
                {
                    return A.X != B.X ? A.X < B.X : A.Y < B.Y;
                });

            // Two pumps are still one gas station.
            std::vector<FLandmark> Landmarks;
            for (const auto& Location : Locations)
            {
                const bool bKnown = std::any_of(Landmarks.begin(), Landmarks.end(), [&](const FLandmark& Other)
                    {
                        return std::abs(Other.X - Location.X) < Kind.Radius &&
                            std::abs(Other.Y - Location.Y) < Kind.Radius;
                    });
                if (bKnown)
                    continue;

                std::wstring TagName = Kind.Tag;
                if (Kind.Count > 0)
                {
                    const int Number = (int)Landmarks.size() % Kind.Count + 1;
                    TagName += (Number < 10 ? L".0" : L".") + std::to_wstring(Number);
                }
                Landmarks.push_back({ (double)Location.X, (double)Location.Y, (double)Location.Z,
                    Kind.Radius, MakeTag(TagName.c_str()) });
            }

            const std::wstring Name = std::wstring(Kind.Tag).substr(std::wstring(Kind.Tag).rfind(L'.') + 1);
            Found += (Found.empty() ? "" : ", ") + std::string(Name.begin(), Name.end()) + " " +
                std::to_string(Landmarks.size());
            GLandmarks.insert(GLandmarks.end(), Landmarks.begin(), Landmarks.end());
        }

        QuestReporter::Log("Landmarks found: " + Found);
    }

    std::vector<FGameplayTag> GetPlaces(AActor* Actor)
    {
        std::vector<FGameplayTag> Places;
        if (GSpots.empty() || GSpotsWorld != UWorld::GetWorld() || !IsLiveQuestObject(Actor))
            return Places;

        const FVector Location = Actor->K2_GetActorLocation();
        const FBuildingSpot* Nearest = nullptr;
        double NearestSquared = 0;
        for (const auto& Spot : GSpots)
        {
            const double X = Spot.X - Location.X, Y = Spot.Y - Location.Y;
            const double Squared = X * X + Y * Y;
            if (!Nearest || Squared < NearestSquared)
            {
                Nearest = &Spot;
                NearestSquared = Squared;
            }
        }

        bool bBiome = false;
        if (Nearest)
        {
            for (const auto& Place : Nearest->Places)
            {
                if (NearestSquared > Place.MaxDistance * Place.MaxDistance)
                    continue;

                Places.push_back(Place.Tag);
                bBiome |= Place.bBiome;
            }
        }

        // The map only names the other ones.
        static const auto GrasslandTag = MakeTag(L"Athena.Location.Biome.Grassland");
        if (!bBiome)
            Places.push_back(GrasslandTag);

        for (const auto& Landmark : GLandmarks)
        {
            const bool bNear = std::abs(Landmark.X - Location.X) <= Landmark.Radius &&
                std::abs(Landmark.Y - Location.Y) <= Landmark.Radius &&
                std::abs(Landmark.Z - Location.Z) <= Landmark.Radius * 2;
            const bool bKnown = std::any_of(Places.begin(), Places.end(),
                [&](const FGameplayTag& Tag) { return Tag.TagName == Landmark.Tag.TagName; });
            if (bNear && !bKnown)
                Places.push_back(Landmark.Tag);
        }
        return Places;
    }

    bool IsInStorm(AFortPlayerPawnAthena* Pawn)
    {
        if (Pawn->HasbIsInAnyStorm() || Pawn->HasbIsOutsideSafeZone())
            return (Pawn->HasbIsInAnyStorm() && Pawn->bIsInAnyStorm) ||
                (Pawn->HasbIsOutsideSafeZone() && Pawn->bIsOutsideSafeZone);

        return Pawn->HasbIsInsideSafeZone() && !Pawn->bIsInsideSafeZone;
    }

    AFortPlayerPawnAthena* GetPawn(AFortPlayerControllerAthena* PlayerController)
    {
        AActor* Pawn = PlayerController->MyFortPawn;
        return IsLiveQuestObject(Pawn) ? Pawn->Cast<AFortPlayerPawnAthena>() : nullptr;
    }

    // The hot spots of this match, which are in gold on the map.
    std::vector<FGameplayTag> GHotSpots;

    // The world whose hot spots are picked.
    TWeakObjectPtr<UWorld> GHotSpotsWorld;

    // The map places a spawner for the supply drones at its named places. As soon as the playlist is loaded, each
    // one asks the game whether it stands in a hot spot, and removes itself if it doesn't. That is long before the
    // bus route is known, which the hot spots depend on. So the ones that were told no are written down here, and
    // those in a hot spot are placed again once the hot spots are picked. All the rest, such as how many drones
    // there are, how high they fly and what they drop, stays with the game's own blueprints and tables.
    struct FDroneSpawner
    {
        double X = 0, Y = 0, Z = 0, Yaw = 0;
        std::vector<std::pair<const char*, std::vector<uint8>>> Settings; // what the map set on this one
    };

    std::vector<FDroneSpawner> GDroneSpawners;
    TWeakObjectPtr<UWorld> GDroneSpawnersWorld;
    bool bDroneSpawnersPlaced = false;

    class AFortPoiManager : public AActor
    {
    public:
        UCLASS_COMMON_MEMBERS(AFortPoiManager);

        DEFINE_PROP(POIsExcludedFromBeginGolden, TArray<FName>);
    };

    constexpr std::pair<const char*, size_t> DroneSpawnerSettings[] =
    {
        { "POISize", 1 }, { "AlwaysSpawn", 1 }, { "HasSpawnLimit", 1 }, { "BonusMaxSpawnAmount", 4 },
        { "HeightOffset", 4 }, { "DespawnAndRespawnTime", 4 }
    };

    UClass* FindDroneSpawnerClass()
    {
        return (UClass*)FindObject<UClass>(
            L"/Game/Athena/Items/Consumables/SuperDingo/B_Athena_SuperDingo_Spawner.B_Athena_SuperDingo_Spawner_C");
    }

    bool IsNamedPlace(const FGameplayTag& Tag)
    {
        return std::string(Tag.TagName.ToString().c_str()).starts_with("Athena.Location.POI.");
    }

    bool IsSameTag(const FGameplayTag& First, const FGameplayTag& Second)
    {
        return First.TagName == Second.TagName;
    }

    bool HasPlace(const std::vector<FGameplayTag>& Places, const FGameplayTag& Place)
    {
        return std::any_of(Places.begin(), Places.end(),
            [&](const FGameplayTag& Tag) { return IsSameTag(Tag, Place); });
    }

    // The named place that a drone spawner belongs to, which is the closest one. Dusty Depot's stand outside of it.
    bool GetNearestNamedPlace(double X, double Y, FGameplayTag& OutPlace)
    {
        bool bFound = false;
        double NearestSquared = 0;
        for (const auto& Spot : GSpots)
        {
            const double Squared = (Spot.X - X) * (Spot.X - X) + (Spot.Y - Y) * (Spot.Y - Y);
            if (bFound && Squared >= NearestSquared)
                continue;

            for (const auto& Place : Spot.Places)
            {
                if (!IsNamedPlace(Place.Tag))
                    continue;

                OutPlace = Place.Tag;
                NearestSquared = Squared;
                bFound = true;
                break;
            }
        }
        return bFound;
    }

    bool IsInHotSpot(double X, double Y)
    {
        FGameplayTag Place{};
        return GetNearestNamedPlace(X, Y, Place) && HasPlace(GHotSpots, Place);
    }

    void RememberDroneSpawner(AActor* Spawner)
    {
        auto World = UWorld::GetWorld();
        if (GDroneSpawnersWorld.Get() != World)
        {
            GDroneSpawners.clear();
            GDroneSpawnersWorld = TWeakObjectPtr<UWorld>(World);
            bDroneSpawnersPlaced = false;
        }

        const FVector Location = Spawner->K2_GetActorLocation();
        const FRotator Rotation = Spawner->K2_GetActorRotation();
        // Some ask twice.
        if (std::any_of(GDroneSpawners.begin(), GDroneSpawners.end(), [&](const FDroneSpawner& Known)
            { return std::hypot(Known.X - (double)Location.X, Known.Y - (double)Location.Y) < 1.0; }))
            return;

        FDroneSpawner Written{ (double)Location.X, (double)Location.Y, (double)Location.Z, (double)Rotation.Yaw };
        for (const auto& [Name, Size] : DroneSpawnerSettings)
        {
            const uint32 Offset = Spawner->GetOffset(Name);
            if (Offset == (uint32)-1)
                continue;

            auto Value = (const uint8*)Spawner + Offset;
            Written.Settings.push_back({ Name, std::vector<uint8>(Value, Value + Size) });
        }
        GDroneSpawners.push_back(std::move(Written));
    }

    void (*IsActorWithinGoldenPOIOG)(UObject*, FFrame&, bool*) = nullptr;
    void IsActorWithinGoldenPOI(UObject* Context, FFrame& Stack, bool* Ret)
    {
        // The spawner asks about itself.
        UObject* Asking = Stack.Object;
        IsActorWithinGoldenPOIOG(Context, Stack, Ret);

        if (*Ret || !IsLiveQuestObject(Asking) ||
            std::string(Asking->Class->Name.ToString().c_str()) != "B_Athena_SuperDingo_Spawner_C")
            return;

        auto Spawner = (AActor*)Asking;
        if (GHotSpotsWorld.Get() != UWorld::GetWorld())
        {
            // One that always spawns stays whatever the answer is.
            const uint32 AlwaysSpawn = Spawner->GetOffset("AlwaysSpawn");
            if (AlwaysSpawn == (uint32)-1 || !GetFromOffset<bool>(Spawner, AlwaysSpawn))
                RememberDroneSpawner(Spawner);
            return;
        }

        const FVector Location = Spawner->K2_GetActorLocation();
        *Ret = IsInHotSpot((double)Location.X, (double)Location.Y);
    }

    void PlaceDroneSpawners(UWorld* World)
    {
        if (GDroneSpawnersWorld.Get() != World)
        {
            QuestReporter::Log("Drones: no spawner has asked for a hot spot yet");
            return;
        }
        if (bDroneSpawnersPlaced)
            return;
        bDroneSpawnersPlaced = true;

        auto SpawnerClass = FindDroneSpawnerClass();
        int Placed = 0;
        for (const auto& Written : GDroneSpawners)
        {
            if (!SpawnerClass || !IsInHotSpot(Written.X, Written.Y))
                continue;

            const FVector Location(Written.X, Written.Y, Written.Z);
            const FRotator Rotation(0, Written.Yaw, 0);
            auto Spawner = UWorld::SpawnActorUnfinished<AActor>(SpawnerClass, Location, Rotation);
            if (!Spawner)
                continue;

            for (const auto& [Name, Value] : Written.Settings)
            {
                const uint32 Offset = Spawner->GetOffset(Name);
                if (Offset != (uint32)-1)
                    memcpy((uint8*)Spawner + Offset, Value.data(), Value.size());
            }
            UWorld::FinishSpawnActor<AActor>(Spawner, Location, Rotation);
            Placed++;
        }
        QuestReporter::Log("Drones: " + std::to_string(Placed) + " of the map's " +
            std::to_string(GDroneSpawners.size()) + " spawners are in a hot spot");
    }

    double RandomPercent()
    {
        static std::mt19937 Generator{ std::random_device{}() };
        return std::uniform_real_distribution<double>(0.0, 100.0)(Generator);
    }

    struct FBusPath
    {
        double StartX = 0, StartY = 0, EndX = 0, EndY = 0;

        double DistanceTo(double X, double Y) const
        {
            const double PathX = EndX - StartX, PathY = EndY - StartY;
            const double Along = (std::clamp)(((X - StartX) * PathX + (Y - StartY) * PathY) /
                (PathX * PathX + PathY * PathY), 0.0, 1.0);
            return std::hypot(X - StartX - PathX * Along, Y - StartY - PathY * Along);
        }
    };

    bool ReadBusPath(AFortGameStateAthena* GameState, FBusPath& Path)
    {
        if (!GameState->HasFlightPathMidLine() || !FAircraftFlightInfo::StaticStruct() ||
            !FAircraftFlightInfo::HasFlightStartLocation() || !FAircraftFlightInfo::HasFlightStartRotation() ||
            !FAircraftFlightInfo::HasFlightSpeed() || !FAircraftFlightInfo::HasTimeTillFlightEnd())
            return false;

        const auto& Flight = GameState->FlightPathMidLine;
        const FVector Start = Flight.FlightStartLocation;
        const double Radians = (double)Flight.FlightStartRotation.Yaw * 3.14159265358979323846 / 180.0;
        const double Speed = Flight.FlightSpeed;
        double Seconds = Flight.TimeTillFlightEnd;
        // The bus is past the island when it may no longer be jumped from.
        if (FAircraftFlightInfo::HasTimeTillDropEnd() && Flight.TimeTillDropEnd > 0)
            Seconds = (std::min)(Seconds, (double)Flight.TimeTillDropEnd);

        Path.StartX = (double)Start.X;
        Path.StartY = (double)Start.Y;
        Path.EndX = Path.StartX + std::cos(Radians) * Speed * Seconds;
        Path.EndY = Path.StartY + std::sin(Radians) * Speed * Seconds;
        const double Length = std::hypot(Path.EndX - Path.StartX, Path.EndY - Path.StartY);
        return std::isfinite(Length) && Length > 1.0;
    }

    // Places that can't be a hot spot for now. The Block is off on this server and its name isn't on the map.
    constexpr const char* HotSpotBlacklist[] = { "Athena.Location.POI.TheBlock" };

    bool IsBlacklisted(const FGameplayTag& Tag)
    {
        const std::string Name = Tag.TagName.ToString().c_str();
        return std::any_of(std::begin(HotSpotBlacklist), std::end(HotSpotBlacklist),
            [&](const char* Place) { return Name == Place; });
    }

    // The names on the map. Each one belongs to a building, and its tag is what the players' game goes by when it
    // turns the name gold. That isn't always the tag of the place: Dusty Depot's name still has Dusty Divot's.
    struct FMapName
    {
        FGameplayTag Tag{};
        FGameplayTag Place{}; // the place its building is in
    };

    std::vector<FMapName> ReadMapNames()
    {
        std::vector<FMapName> Names;
        if (!ABuildingFoundation::StaticClass())
            return Names;

        TArray<AActor*> Buildings{};
        Utils::GetAll(ABuildingFoundation::StaticClass(), Buildings);
        for (auto& Building : Buildings)
        {
            auto Foundation = (ABuildingFoundation*)Building;
            if (!Foundation->HasMapLocationTag())
                break;

            FMapName Name{ Foundation->MapLocationTag };
            if (!IsNamedPlace(Name.Tag))
                continue;

            const FVector Location = Building->K2_GetActorLocation();
            if (GetNearestNamedPlace((double)Location.X, (double)Location.Y, Name.Place))
                Names.push_back(Name);
        }
        Buildings.Free();
        return Names;
    }

    // The tag of a place's name on the map. Returns false if the map doesn't show one.
    bool GetMapNameTag(const std::vector<FMapName>& Names, const FGameplayTag& Place, FGameplayTag& OutTag)
    {
        auto Name = std::find_if(Names.begin(), Names.end(),
            [&](const FMapName& Known) { return IsSameTag(Known.Tag, Place); });
        if (Name == Names.end())
            Name = std::find_if(Names.begin(), Names.end(),
                [&](const FMapName& Known) { return IsSameTag(Known.Place, Place); });
        if (Name == Names.end())
            return false;

        OutTag = Name->Tag;
        return true;
    }

    struct FHotSpotCandidate
    {
        FGameplayTag Tag{};
        FGameplayTag NameTag{}; // of its name on the map
        double X = 0, Y = 0;
        int Buildings = 0;
    };

    std::vector<FHotSpotCandidate> GetHotSpotCandidates(UWorld* World)
    {
        // With drone spawners on the map, only the places that have some.
        std::vector<FGameplayTag> DronePlaces;
        const auto AddDronePlace = [&](double X, double Y)
            {
                FGameplayTag Place{};
                if (GetNearestNamedPlace(X, Y, Place) && !HasPlace(DronePlaces, Place))
                    DronePlaces.push_back(Place);
            };
        if (GDroneSpawnersWorld.Get() == World)
        {
            for (const auto& Spawner : GDroneSpawners)
                AddDronePlace(Spawner.X, Spawner.Y);
        }
        if (auto SpawnerClass = FindDroneSpawnerClass())
        {
            TArray<AActor*> Waiting{}; // those that haven't asked yet
            Utils::GetAll(SpawnerClass, Waiting);
            for (auto& Spawner : Waiting)
            {
                const FVector Location = Spawner->K2_GetActorLocation();
                AddDronePlace((double)Location.X, (double)Location.Y);
            }
            Waiting.Free();
        }

        const auto IsExcluded = [](const FGameplayTag& Tag)
            {
                if (!AFortPoiManager::StaticClass())
                    return false;
                auto Manager = AFortPoiManager::GetDefaultObj();
                if (!Manager || !Manager->HasPOIsExcludedFromBeginGolden())
                    return false;

                auto& Excluded = Manager->POIsExcludedFromBeginGolden;
                for (int i = 0; i < Excluded.Num(); i++)
                {
                    if (Excluded.Get(i, FGameplayTag::Size()) == Tag.TagName)
                        return true;
                }
                return false;
            };

        // Only places whose name can turn gold, unless no name could be read at all.
        const auto MapNames = ReadMapNames();
        QuestReporter::Log("Hot spots: " + std::to_string(MapNames.size()) + " names on the map can turn gold");

        std::vector<FHotSpotCandidate> Candidates;
        for (const auto& Spot : GSpots)
        {
            for (const auto& Place : Spot.Places)
            {
                if (!IsNamedPlace(Place.Tag) || IsBlacklisted(Place.Tag) || (!DronePlaces.empty() && !HasPlace(DronePlaces, Place.Tag)) ||
                    IsExcluded(Place.Tag))
                    continue;

                auto Known = std::find_if(Candidates.begin(), Candidates.end(),
                    [&](const FHotSpotCandidate& Candidate) { return IsSameTag(Candidate.Tag, Place.Tag); });
                if (Known == Candidates.end())
                {
                    FGameplayTag NameTag = Place.Tag;
                    if (!MapNames.empty() && !GetMapNameTag(MapNames, Place.Tag, NameTag))
                        continue;

                    Candidates.push_back({ Place.Tag, NameTag });
                    Known = Candidates.end() - 1;
                }
                Known->X += Spot.X;
                Known->Y += Spot.Y;
                Known->Buildings++;
            }
        }
        for (auto& Candidate : Candidates)
        {
            Candidate.X /= Candidate.Buildings;
            Candidate.Y /= Candidate.Buildings;
        }
        return Candidates;
    }

    // GoldenPoiPercents holds the chance of one hot spot, of two, and so on.
    int RollHotSpotCount(AFortAthenaMapInfo* MapInfo, AFortGameStateAthena* GameState, int Most)
    {
        if (!MapInfo || !MapInfo->HasGoldenPoiPercents())
            return (std::min)(1, Most);

        const double Roll = RandomPercent();
        double Total = 0;
        for (int Count = 1; Count <= Most; Count++)
        {
            Total += AFortGameMode::ReadMatchValue(MapInfo->GoldenPoiPercents, GameState, (float)Count);
            if (Roll < Total)
                return Count;
        }
        return 0;
    }

    // The game marks them in what it tells the players, but nothing on this server picks them. Waits for the bus
    // route until the match starts. Returns whether it is done.
    bool PickHotSpots(UWorld* World, bool bLastChance)
    {
        auto GameState = (AFortGameStateAthena*)World->GameState;
        if (!IsLiveQuestObject(GameState))
            return false;
        if (!GameState->HasGoldenPoiLocationTags())
        {
            QuestReporter::Log("Hot spots: this version keeps them somewhere else, so there are none");
            return true;
        }

        FBusPath Path;
        const bool bHasPath = ReadBusPath(GameState, Path);
        if (!bHasPath && !bLastChance)
            return false;

        // Once more if the map wasn't ready before.
        if (GSpots.empty())
            ReadSpots(World);
        if (GSpots.empty())
            return true;

        auto& Marked = GameState->GoldenPoiLocationTags;
        if (Marked.GameplayTags.Num() == 0)
        {
            auto MapInfo = GameState->HasMapInfo() ? GameState->MapInfo : nullptr;
            auto Candidates = GetHotSpotCandidates(World);
            const int Count = RollHotSpotCount(MapInfo, GameState, (int)Candidates.size());
            const bool bHasPathRules = bHasPath && MapInfo && MapInfo->HasGoldenPoiPercentOfSelectedAtBusPathEnd() &&
                MapInfo->HasGoldenPoiDistanceAroundBusPathEnd() &&
                MapInfo->HasGoldenPoiDistanceMustBeAwayFromBusPath();

            for (int i = 0; i < Count; i++)
            {
                // Each one is either close to where the bus route ends or far from the whole route.
                std::vector<size_t> Fitting;
                if (bHasPathRules)
                {
                    const float Row = (float)Count;
                    const bool bAtEnd = RandomPercent() < AFortGameMode::ReadMatchValue(
                        MapInfo->GoldenPoiPercentOfSelectedAtBusPathEnd, GameState, Row);
                    const double Around = AFortGameMode::ReadMatchValue(
                        MapInfo->GoldenPoiDistanceAroundBusPathEnd, GameState, Row);
                    const double Away = AFortGameMode::ReadMatchValue(
                        MapInfo->GoldenPoiDistanceMustBeAwayFromBusPath, GameState, Row);
                    for (size_t j = 0; j < Candidates.size(); j++)
                    {
                        const auto& Place = Candidates[j];
                        if (bAtEnd ? std::hypot(Place.X - Path.EndX, Place.Y - Path.EndY) <= Around
                            : Path.DistanceTo(Place.X, Place.Y) >= Away)
                            Fitting.push_back(j);
                    }
                }

                // On some routes no place fits.
                if (Fitting.empty())
                {
                    for (size_t j = 0; j < Candidates.size(); j++)
                        Fitting.push_back(j);
                }

                const size_t Picked = Fitting[(std::min)((size_t)(RandomPercent() / 100.0 * Fitting.size()),
                    Fitting.size() - 1)];
                Marked.GameplayTags.Add(Candidates[Picked].Tag, FGameplayTag::Size());
                // The name on the map needs its own tag to turn gold.
                if (!IsSameTag(Candidates[Picked].NameTag, Candidates[Picked].Tag))
                    Marked.GameplayTags.Add(Candidates[Picked].NameTag, FGameplayTag::Size());
                Candidates.erase(Candidates.begin() + Picked);
            }
        }

        GHotSpots.clear();
        for (int i = 0; i < Marked.GameplayTags.Num(); i++)
        {
            GHotSpots.push_back(Marked.GameplayTags.Get(i, FGameplayTag::Size()));
            QuestReporter::Log("Hot spot: " + std::string(GHotSpots.back().TagName.ToString().c_str()));
        }
        GHotSpotsWorld = TWeakObjectPtr<UWorld>(World);
        PlaceDroneSpawners(World);
        return true;
    }

    // Tags with memory of their own. A plain copy shares it with the original, which breaks when adding.
    struct FOwnedTags
    {
        FGameplayTagContainer Tags{};

        FOwnedTags() = default;
        explicit FOwnedTags(const FGameplayTagContainer& Other) { Tags.AppendTags(Other); }
        FOwnedTags(const FOwnedTags&) = delete;
        FOwnedTags& operator=(const FOwnedTags&) = delete;

        ~FOwnedTags()
        {
            if (Tags.GameplayTags.Num() > 0)
                Tags.GameplayTags.Free();
            if (Tags.ParentTags.Num() > 0)
                Tags.ParentTags.Free();
        }

        void Add(const FGameplayTag& Tag)
        {
            if (!Tags.HasTag(Tag))
                Tags.GameplayTags.Add(Tag, FGameplayTag::Size());
        }

        void AddPlaces(AActor* Actor)
        {
            static const auto HotSpotTag = MakeTag(L"Athena.Location.POI.Golden");
            for (const auto& Tag : GetPlaces(Actor))
            {
                Add(Tag);
                if (std::any_of(GHotSpots.begin(), GHotSpots.end(),
                    [&](const FGameplayTag& HotSpot) { return HotSpot.TagName == Tag.TagName; }))
                    Add(HotSpotTag);
            }
        }
    };

    // Some challenges need an outfit or a pickaxe, which the game knows by its tags.
    void AddCosmetics(FOwnedTags& Tags, AFortPlayerControllerAthena* PlayerController)
    {
        if (!PlayerController->HasCosmeticLoadoutPC())
            return;

        const auto Add = [&](const UObject* Cosmetic)
            {
                auto Item = IsLiveQuestObject(Cosmetic) ? Cosmetic->Cast<UFortItemDefinition>() : nullptr;
                if (Item && Item->HasGameplayTags())
                    Tags.Tags.AppendTags(Item->GameplayTags);
            };
        Add(PlayerController->CosmeticLoadoutPC.Character);
        Add(PlayerController->CosmeticLoadoutPC.Pickaxe);
    }

    // Time spent on challenges since the last frame, for the slow frames in NexusQuests.log.
    double GChallengeMs = 0;
    double GTagsMs = 0, GAccoladeMs = 0, GProgressMs = 0; // parts of it
    int GChallengeEvents = 0;
    int GChallengeDepth = 0;

    double GetTimeMs()
    {
        LARGE_INTEGER Now{}, Frequency{};
        QueryPerformanceCounter(&Now);
        QueryPerformanceFrequency(&Frequency);
        return (double)Now.QuadPart * 1000.0 / (double)Frequency.QuadPart;
    }

    struct FChallengeTimer
    {
        const double StartMs = GetTimeMs();

        FChallengeTimer()
        {
            GChallengeDepth++;
        }

        ~FChallengeTimer()
        {
            // An event inside another one is already part of that one's time.
            if (--GChallengeDepth == 0)
            {
                GChallengeMs += GetTimeMs() - StartMs;
                GChallengeEvents++;
            }
        }
    };

    // The game only tells the player's own copy about progress, so without this it is gone after the match.
    void ReportQuestProgress(AFortPlayerControllerAthena* PlayerController, UFortQuestItem* QuestItem,
        UFortQuestObjectiveInfo* Objective, int Count, bool bQuestCompleted)
    {
        auto QuestDefinition = QuestItem->ItemDefinition;
        const std::string PlayerName = GetQuestPlayerName(PlayerController);
        if (PlayerName.empty())
            return;

        const std::string QuestName = QuestDefinition->Name.ToString().c_str();
        const auto Report = [&](UFortQuestObjectiveInfo* Info, int Added)
            {
                QuestReporter::Report(PlayerName, QuestName, Info->BackendName.ToString().c_str(),
                    Added, Info->RequiredCount);
            };

        if (!QuestDefinition->HasbAthenaMustCompleteInSingleMatch() ||
            !QuestDefinition->bAthenaMustCompleteInSingleMatch)
        {
            Report(Objective, Count);
            return;
        }

        // Has to be done in one match, so progress only counts once all of it is there.
        if (!bQuestCompleted)
            return;

        for (auto& Info : QuestItem->Objectives)
        {
            if (IsObjectiveFinished(Info))
                Report(Info, Info->RequiredCount);
        }
    }
}

// Most players that were alive at once in this match, to know how many someone outlived.
static int GMostAlive = 0;

static AFortPlayerStateAthena* GetQuestPlayerState(const AActor* Controller)
{
    auto PlayerController = IsLiveQuestObject(Controller) ? Controller->Cast<AFortPlayerControllerAthena>() : nullptr;
    const UObject* PlayerState = PlayerController ? PlayerController->PlayerState : nullptr;
    return IsLiveQuestObject(PlayerState) ? (AFortPlayerStateAthena*)PlayerState->Cast<AFortPlayerStateAthena>() : nullptr;
}

// Everyone who is still in the match, with the bots that play like a player, but without this one.
static std::vector<AFortPlayerStateAthena*> GetOthersAlive(const AActor* PlayerController)
{
    std::vector<AFortPlayerStateAthena*> Alive;
    auto GameMode = (AFortGameModeAthena*)UWorld::GetWorld()->AuthorityGameMode;
    if (!IsLiveQuestObject(GameMode))
        return Alive;

    const auto Add = [&](const TArray<AActor*>& Controllers)
        {
            for (int32 i = 0; i < Controllers.Num(); i++)
            {
                auto PlayerState = Controllers[i] != PlayerController ? GetQuestPlayerState(Controllers[i]) : nullptr;
                if (PlayerState && std::find(Alive.begin(), Alive.end(), PlayerState) == Alive.end())
                    Alive.push_back(PlayerState);
            }
        };
    if (GameMode->HasAlivePlayers())
        Add(GameMode->AlivePlayers);
    if (GameMode->HasAliveBots())
        Add(GameMode->AliveBots);
    return Alive;
}

// The numbers that challenges ask for. Returns false for one this doesn't know.
static bool GetQuestNumber(std::string_view Name, AActor* PlayerController, UObject* TargetObject, double& Value)
{
    auto PlayerState = GetQuestPlayerState(PlayerController);
    auto GameMode = (AFortGameModeAthena*)UWorld::GetWorld()->AuthorityGameMode;
    auto GameState = IsLiveQuestObject(GameMode) ? (AFortGameStateAthena*)GameMode->GameState : nullptr;
    if (!PlayerState || !IsLiveQuestObject(GameState))
        return false;

    if (Name == "Athena.KillDistance")
    {
        AActor* Pawn = GetPawn((AFortPlayerControllerAthena*)PlayerController);
        auto Target = IsLiveQuestObject(TargetObject) ? TargetObject->Cast<AActor>() : nullptr;
        if (!Pawn || !Target)
            return false;

        const auto From = Pawn->K2_GetActorLocation(), To = Target->K2_GetActorLocation();
        const double X = From.X - To.X, Y = From.Y - To.Y, Z = From.Z - To.Z;
        Value = std::sqrt(X * X + Y * Y + Z * Z) / 100.0; // in meters
        return true;
    }

    if (Name == "Athena.MaxTeamSize")
    {
        auto Playlist = AFortGameMode::GetActivePlaylist(GameState);
        if (!Playlist)
            return false;

        Value = Playlist->HasMaxTeamSize() ? Playlist->MaxTeamSize
            : Playlist->HasMaxSquadSize() ? Playlist->MaxSquadSize : 0;
        return Value > 0;
    }

    if (Name == "Athena.Kills")
    {
        Value = PlayerState->GetEffectiveKillScore();
        return true;
    }

    // The server doesn't know who is friends with whom, so real players in the same squad count.
    if (Name == "SquadFriend.Count" || Name == "SquadPcbFriend.Count")
    {
        Value = 0;
        if (Name == "SquadPcbFriend.Count" || !GameState->HasPlayerArray())
            return true;

        for (int32 i = 0; i < GameState->PlayerArray.Num(); i++)
        {
            auto Other = GameState->PlayerArray[i];
            if (IsLiveQuestObject(Other) && Other != PlayerState && Other->TeamIndex == PlayerState->TeamIndex &&
                Other->SquadId == PlayerState->SquadId && !(Other->HasbIsABot() && Other->bIsABot))
                Value++;
        }
        return true;
    }

    if (Name == "Athena.Rank" || Name == "Athena.Outlived")
    {
        const auto Others = GetOthersAlive(PlayerController);
        if (Name == "Athena.Outlived")
        {
            Value = (std::max)(0, GMostAlive - 1 - (int)Others.size());
            return true;
        }

        const bool bEnded = GUI::gsStatus.load(std::memory_order_acquire) == Ended;
        const bool bKnowsWinner = bEnded && GameState->HasWinningTeam() && GameState->WinningTeam > 0 &&
            GameState->WinningTeam < 255;
        if (bKnowsWinner && GameState->WinningTeam == PlayerState->TeamIndex)
        {
            Value = 1;
            return true;
        }

        // The own team and every other team that is still there.
        std::unordered_set<int> Teams{ PlayerState->TeamIndex };
        for (const auto Other : Others)
            Teams.insert(Other->TeamIndex);
        Value = (std::max)((int)Teams.size(), bKnowsWinner ? 2 : 1);
        return true;
    }

    return false;
}

static bool IsConditionMet(const FString& InCondition, const FGameplayTagContainer& TargetTags,
    const FGameplayTagContainer& SourceTags, const FGameplayTagContainer& ContextTags,
    AActor* PlayerController, UObject* TargetObject)
{
    if (InCondition.Num() <= 1)
        return true;

    const auto Text = InCondition.ToString();
    auto HasTag = [&](std::string_view Container, std::string_view TagName)
        {
            // Asking the game for a name is slow, and the same few come back all the time.
            static std::unordered_map<std::string, FGameplayTag> KnownTags;
            const auto [Known, bNew] = KnownTags.try_emplace(std::string(TagName));
            if (bNew)
                Known->second = FGameplayTag(FName(UEAllocatedWString(TagName.begin(), TagName.end()).c_str()));
            const FGameplayTag& Tag = Known->second;
            const auto& Tags = Container == "Target.Tags" ? TargetTags
                : Container == "Source.Tags" ? SourceTags : ContextTags;
            return Tags.HasTag(Tag);
        };

    auto GetNumber = [&](std::string_view Name, double& Value)
        {
            return GetQuestNumber(Name, PlayerController, TargetObject, Value);
        };

    TQuestCondition Condition(std::string_view(Text.data(), Text.size()), HasTag, GetNumber);
    const bool bMet = Condition.Evaluate();

    if (!Condition.bUnderstood)
    {
        static std::unordered_set<std::string> Logged;
        if (Logged.emplace(Text.c_str()).second)
            QuestReporter::Log(std::string("Unknown challenge condition: ") + Text.c_str());
    }

    return bMet;
}

void GiveAccolade(AFortPlayerControllerAthena* PlayerController,
    UFortAccoladeItemDefinition* Accolade, FPrimaryAssetId AssetId)
{
    if (!IsLiveQuestObject(PlayerController) || !IsLiveQuestObject(Accolade) ||
        !PlayerController->HasXPComponent() || !IsLiveQuestObject(PlayerController->XPComponent))
    {
        return;
    }

    printf("GiveAccolade %s\n", Accolade->Name.ToString().c_str());

    auto Info = (FXPEventInfo*)malloc(FXPEventInfo::Size());
    memset(Info, 0, FXPEventInfo::Size());

    Info->Accolade = AssetId;

    float XpValue = Accolade->XpRewardAmount.Evaluate();

    if (XpValue == 0)
        UDataTableFunctionLibrary::EvaluateCurveTableRow(Accolade->XpRewardAmount.Curve.CurveTable,
            FName(L"Default_Medal"), Accolade->XpRewardAmount.Value, nullptr, &XpValue, FString());

    Info->EventXpValue = (int32)XpValue;
    Info->RestedValuePortion = Info->EventXpValue;
    Info->RestedXPRemaining = Info->EventXpValue;
    Info->TotalXpEarnedInMatch = Info->EventXpValue + PlayerController->XPComponent->TotalXpEarned;
    Info->Priority = Accolade->Priority;
    Info->SimulatedText = Accolade->HasDescription() ? Accolade->Description : Accolade->ItemDescription;
    if (FXPEventInfo::HasSimulatedName())
        Info->SimulatedName = Accolade->HasDisplayName() ? Accolade->DisplayName : Accolade->ItemName;
    Info->EventName = Accolade->Name;
    Info->SeasonBoostValuePortion = 0;
    if (FXPEventInfo::HasPlayerController())
        Info->PlayerController = PlayerController;

    PlayerController->XPComponent->MatchXp += Info->EventXpValue;
    PlayerController->XPComponent->TotalXpEarned += Info->EventXpValue;

    PlayerController->XPComponent->OnXPEvent(*Info);
    free(Info);

    if (Accolade->AccoladeType == 2)
    {
        PlayerController->XPComponent->MedalsEarned.Add(Accolade);
        PlayerController->XPComponent->ClientMedalsRecived(PlayerController->XPComponent->PlayerAccolades);
    }
}

std::unordered_map<UFortQuestManager*, std::unordered_set<UFortQuestItemDefinition*>> OncePerMatchMap;
void ProgressQuest(UFortQuestManager* _this, AFortPlayerControllerAthena* PlayerController,
    UFortQuestItem* QuestItem, FName BackendName, int Count)
{
    if (!IsLiveQuestObject(_this) || !IsLiveQuestObject(PlayerController) ||
        !IsLiveQuestObject(QuestItem))
    {
        return;
    }

    auto QuestDefinition = QuestItem->ItemDefinition;
    if (!IsLiveQuestObject(QuestDefinition))
        return;

    auto QuestObjectivePtr = QuestItem->Objectives.Search([&](UFortQuestObjectiveInfo* Obj)
        {
            return IsLiveQuestObject(Obj) && Obj->BackendName == BackendName;
        });

    if (!QuestObjectivePtr)
        return;

    if (QuestDefinition->HasbAthenaUpdateObjectiveOncePerMatch() && QuestDefinition->bAthenaUpdateObjectiveOncePerMatch)
    {
        auto& OncePerMatchSet = OncePerMatchMap[_this];
        if (OncePerMatchSet.contains(QuestDefinition))
            return;

        OncePerMatchSet.emplace(QuestDefinition);
    }

    auto QuestObjective = *QuestObjectivePtr;
    if (!IsLiveQuestObject(QuestObjective))
        return;

    auto AcheivedCount = QuestObjective->AchievedCount;

    // Damage and the like can go past the target, which would never count as completed.
    Count = (std::min)(Count, (int)(QuestObjective->RequiredCount - AcheivedCount));
    if (Count <= 0)
        return;

    bool bAllObjectivesCompleted = AcheivedCount + Count == QuestObjective->RequiredCount;

    if (bAllObjectivesCompleted)
    {
        int Finished = 1;
        for (auto& Objective : QuestItem->Objectives)
        {
            if (Objective != QuestObjective && IsObjectiveFinished(Objective))
                Finished++;
        }

        bAllObjectivesCompleted = Finished >= GetNeededObjectives(QuestItem);
    }

    printf("[Quests] %s Completed: %s\n", BackendName.ToString().c_str(),
        (AcheivedCount + Count == QuestObjective->RequiredCount) ? "true" : "false");
    // keep it the same damnit
    _this->SelfCompletedUpdatedQuest(PlayerController, QuestDefinition, BackendName,
        AcheivedCount + Count, Count, nullptr,
        AcheivedCount + Count == QuestObjective->RequiredCount, bAllObjectivesCompleted);

    if (!UFortQuestManager::SelfCompletedUpdatedQuest__Ptr)
        _this->HandleQuestUpdated(PlayerController, QuestDefinition, BackendName,
            AcheivedCount + Count, Count, nullptr,
            AcheivedCount + Count == QuestObjective->RequiredCount, bAllObjectivesCompleted);
    else if (!UFortQuestManager::HandleQuestUpdated__Ptr)
        _this->HandleQuestObjectiveUpdated(PlayerController, QuestDefinition, BackendName,
            AcheivedCount + Count, Count, nullptr,
            AcheivedCount + Count == QuestObjective->RequiredCount, bAllObjectivesCompleted);
    else if (!UFortQuestManager::HandleQuestObjectiveUpdated__Ptr)
    {
        UFortQuestManagerComponent_Athena* QuestManagerComp = nullptr;

        for (auto& Component : _this->Components)
        {
            if (!IsLiveQuestObject(Component))
                continue;
            if (auto CastedComp = Component->Cast<UFortQuestManagerComponent_Athena>())
            {
                QuestManagerComp = CastedComp;
                break;
            }
        }

        if (QuestManagerComp)
            QuestManagerComp->HandleQuestObjectiveUpdated(PlayerController, QuestDefinition,
                BackendName, AcheivedCount + Count, Count, nullptr,
                AcheivedCount + Count == QuestObjective->RequiredCount, bAllObjectivesCompleted);
    }

    if (PlayerController->HasXPComponent() && IsLiveQuestObject(PlayerController->XPComponent))
    {
        PlayerController->XPComponent->QuestObjectiveUpdated(PlayerController, QuestDefinition,
            BackendName, Count, AcheivedCount + Count == QuestObjective->RequiredCount,
            bAllObjectivesCompleted);
    }

    // The calls above only reach the player. Without this the server starts from the old count every time.
    if (QuestObjective->AchievedCount == AcheivedCount)
        QuestObjective->AchievedCount = AcheivedCount + Count;
    GProgressCount++;

    ReportQuestProgress(PlayerController, QuestItem, QuestObjective, Count, bAllObjectivesCompleted);
}

// Time trials and the like don't use tags: they name the row of the challenge table themselves. This is
// that row, for the next event only.
static const FDataTableRowHandle* GNamedRow = nullptr;

std::unordered_map<AActor*, std::unordered_map<int32_t, int32_t>> CountThresholdMap;
std::unordered_set<UFortAccoladeItemDefinition*> OnlyOnceMap;

bool UFortQuestManager::TrySendStatEvent(AActor* PlayerController,
    long long StatEvent, int32 Count, bool bAllowQueueStatEvent,
    UObject* TargetObject, FGameplayTagContainer TargetTags,
    FGameplayTagContainer AdditionalSourceTags, bool* QuestActive, bool* QuestCompleted)
{
    if (!IsQuestStatDispatchReady(PlayerController, StatEvent, true))
        return false;

    auto FortPC = PlayerController->Cast<AFortPlayerControllerAthena>();
    auto QuestManager = FortPC ? FortPC->GetQuestManager(1) : nullptr;
    if (!IsLiveQuestObject(QuestManager))
    {
        SDK::DbgLog("[QuestManager] skipped stat event=%lld controller=%p: "
            "quest manager unavailable\n", StatEvent, (void*)FortPC);
        return false;
    }

    QuestManager->SendStatEvent(PlayerController, StatEvent, Count,
        bAllowQueueStatEvent, TargetObject, TargetTags,
        AdditionalSourceTags, QuestActive, QuestCompleted);
    return true;
}

void UFortQuestManager::SendStatEvent__Internal(AActor* PlayerController, long long StatEvent,
    int32 Count, UObject* TargetObject, FGameplayTagContainer TargetTags,
    FGameplayTagContainer SourceTags, FGameplayTagContainer ContextTags, bool* QuestActive,
    bool* QuestCompleted)
{
    const auto NamedRow = GNamedRow;
    GNamedRow = nullptr;

    if (!this || !IsQuestStatDispatchReady(PlayerController, StatEvent, false))
        return;

    // Those rows have no tags to tell them apart, so without a name all of them would count.
    if (!NamedRow && StatEvent == EFortQuestObjectiveStatEvent::GetCustom())
        return;

    // Finishing a challenge can send new events, which must not go on forever.
    if (GChallengeDepth >= 4)
        return;

    FChallengeTimer Timer;

    // Where it happened, which the game itself doesn't know on a server.
    FOwnedTags OwnTargetTags(TargetTags), OwnSourceTags(SourceTags);
    if (auto Pawn = GetPawn((AFortPlayerControllerAthena*)PlayerController))
    {
        static const auto InsideSafeZoneTag = MakeTag(L"Gameplay.InsideSafeZone");
        OwnSourceTags.AddPlaces(Pawn);
        if (!IsInStorm(Pawn))
            OwnSourceTags.Add(InsideSafeZoneTag);
    }
    AddCosmetics(OwnSourceTags, (AFortPlayerControllerAthena*)PlayerController);
    if (IsLiveQuestObject(TargetObject) && TargetObject->IsA<AFortPlayerPawnAthena>())
    {
        static const auto InsideSafeZoneTag = MakeTag(L"Gameplay.InsideSafeZone");
        OwnTargetTags.AddPlaces((AActor*)TargetObject);
        if (!IsInStorm((AFortPlayerPawnAthena*)TargetObject))
            OwnTargetTags.Add(InsideSafeZoneTag);
    }
    TargetTags = OwnTargetTags.Tags;
    SourceTags = OwnSourceTags.Tags;

    static auto XPTable = FindObject<UDataTable>(L"/Game/Athena/Items/Quests/AthenaObjectiveStatXPTable.AthenaObjectiveStatXPTable");
    auto FortPC = (AFortPlayerControllerAthena*)PlayerController;
    const bool bHasLiveXPComponent = FortPC->HasXPComponent() &&
        IsLiveQuestObject(FortPC->XPComponent);

    const double AccoladesStartMs = GetTimeMs();
    GTagsMs += AccoladesStartMs - Timer.StartMs;
    if (!NamedRow && IsLiveQuestObject(XPTable) && bHasLiveXPComponent)
    {
        for (const auto& [ Key, Value ] : XPTable->RowMap)
        {
            auto Row = (FFortQuestObjectiveStatXPTableRow*)Value;
            if (!Row)
                continue;

            if (Row->Type != (uint8_t)StatEvent) // todo: fix this count threshold stuff
                continue;

            if (!Row->HasAccoladePrimaryAssetId())
                break;

            if (!TargetTags.HasAll(Row->TargetTags))
                continue;

            if (!SourceTags.HasAll(Row->SourceTags))
                continue;

            if (!ContextTags.HasAll(Row->ContextTags))
                continue;

            if (FFortQuestObjectiveStatXPTableRow::HasExcludeTargetTags() && TargetTags.HasAny(Row->ExcludeTargetTags))
                continue;

            if (FFortQuestObjectiveStatXPTableRow::HasExcludeSourceTags() && SourceTags.HasAny(Row->ExcludeSourceTags))
                continue;

            if (FFortQuestObjectiveStatXPTableRow::HasExcludeContextTags() && ContextTags.HasAny(Row->ExcludeContextTags))
                continue;

            if (!IsConditionMet(Row->Condition, TargetTags, SourceTags, ContextTags, PlayerController, TargetObject))
                continue;

            // Last, because asking the game for it is slow.
            auto Accolade = (UFortAccoladeItemDefinition*)UKismetSystemLibrary::GetObjectFromPrimaryAssetId(Row->AccoladePrimaryAssetId);

            if (!Accolade)
                continue;

            if (Row->bOnceOnly && OnlyOnceMap.contains(Accolade))
                continue;

            if (PlayerController)
            {
                auto& PrimaryAssetName = *(int32*)(__int64(&Row->AccoladePrimaryAssetId) + (VersionInfo.FortniteVersion >= 20 ? 4 : 8));
                if (PlayerController)
                    CountThresholdMap[PlayerController][PrimaryAssetName] += Count;

                if (Row->CountThreshhold > 0 && CountThresholdMap[PlayerController][PrimaryAssetName] != Row->CountThreshhold)
                    continue;

                auto AccoladeCount = 0;
                for (auto& AthenaAccolade : FortPC->XPComponent->PlayerAccolades)
                {
                    if (AthenaAccolade.AccoladeDef == Accolade)
                    {
                        AccoladeCount = AthenaAccolade.Count;
                        break;
                    }
                }

                printf("%s %d\n", Accolade->Name.ToString().c_str(), AccoladeCount);
                if (AccoladeCount > Row->MaxCount)
                    continue;

                if (Row->bOnceOnly)
                    OnlyOnceMap.emplace(Accolade);

                GiveAccolade(FortPC, Accolade, Row->AccoladePrimaryAssetId);
            }
        }
    }

    GAccoladeMs += GetTimeMs() - AccoladesStartMs;

    // Once per player, to see in NexusQuests.log whether the server has the player's quests.
    static std::unordered_set<UFortQuestManager*> LoggedManagers;
    if (LoggedManagers.emplace(this).second)
    {
        const std::string PlayerName = GetQuestPlayerName(FortPC);
        if (!PlayerName.empty())
            QuestReporter::Log(PlayerName + " has " + std::to_string(CurrentQuests.Num()) + " quests on the server");
    }

    FindLockedQuests(this);

    // By number, because a finished challenge can add new ones to the list.
    for (int32 QuestIndex = 0; QuestIndex < CurrentQuests.Num(); QuestIndex++)
    {
        auto Quest = CurrentQuests[QuestIndex];
        if (!Quest || !Quest->ItemDefinition || !CanUseStatEvent(Quest->ItemDefinition, StatEvent))
            continue;

        if (!IsLiveQuestObject(Quest))
            continue;

        auto QuestDefinition = Quest->ItemDefinition;
        if (!IsLiveQuestObject(QuestDefinition))
            continue;

        // Asking the game whether something is finished is slow, so only for what the event is about.
        const auto Progress = [&](const FName& BackendName)
            {
                const double StartMs = GetTimeMs();
                if (!Quest->HasCompletedQuest() && !Quest->HasCompletedObjectiveWithName(BackendName) &&
                    !IsQuestLocked(this, QuestDefinition))
                    ProgressQuest(this, FortPC, Quest, BackendName, Count);
                GProgressMs += GetTimeMs() - StartMs;
            };

        for (int i = 0; i < QuestDefinition->Objectives.Num(); i++)
        {
            auto& Objective = QuestDefinition->Objectives.Get(i, FFortMcpQuestObjectiveInfo::Size());

            if (Objective.ObjectiveStatHandle.RowName.IsValid() && IsLiveQuestObject(
                    Objective.ObjectiveStatHandle.DataTable))
            {
                auto Row = FindStatRow(Objective.ObjectiveStatHandle);
                if (!Row || Row->Type != StatEvent)
                    continue;

                if (NamedRow)
                {
                    if (Objective.ObjectiveStatHandle.RowName == NamedRow->RowName)
                        Progress(Objective.BackendName);
                    continue;
                }

                if (!TargetTags.HasAll(Row->TargetTagContainer))
                    continue;

                if (!SourceTags.HasAll(Row->SourceTagContainer))
                    continue;

                if (VersionInfo.FortniteVersion >= 10 && !ContextTags.HasAll(Row->ContextTagContainer))
                    continue;

                if (!IsConditionMet(Row->Condition, TargetTags, SourceTags, ContextTags, PlayerController, TargetObject))
                    continue;

                Progress(Objective.BackendName);
            }
            else if (!NamedRow)
            {
                if (FFortMcpQuestObjectiveInfo::HasInlineObjectiveStats())
                {
                    for (int i = 0; i < Objective.InlineObjectiveStats.Num(); i++)
                    {
                        auto& ObjectiveStat = Objective.InlineObjectiveStats.Get(i, FFortQuestObjectiveStat::Size());

                        if (ObjectiveStat.Type != StatEvent)
                            continue;

                        bool bFound = true;
                        for (int i = 0; i < ObjectiveStat.TagConditions.Num(); i++)
                        {
                            auto& Condition = ObjectiveStat.TagConditions.Get(i, FInlineObjectiveStatTagCheckEntry::Size());

                            auto& Tag = FInlineObjectiveStatTagCheckEntry::HasTag() ? Condition.Tag : Condition.tag;

                            bool bHasTag = false;
                            switch (Condition.Type)
                            {
                            case Target:
                                bHasTag = TargetTags.HasTag(Tag);
                                break;
                            case Source:
                                bHasTag = SourceTags.HasTag(Tag);
                                break;
                            case Context:
                                bHasTag = ContextTags.HasTag(Tag);
                                break;
                            }

                            if (Condition.Require ? !bHasTag : bHasTag)
                            {
                                bFound = false;
                                break;
                            }
                        }

                        if (!bFound)
                            continue;

                        if (!IsConditionMet(ObjectiveStat.Condition, TargetTags, SourceTags, ContextTags,
                                PlayerController, TargetObject))
                            continue;

                        Progress(Objective.BackendName);
                    }
                }
            }
        }
    }
}

bool bHasQueueStatEvent = false;

// ComplexCustom events used to be skipped before version 12, because of a crash nobody had found.
// Rifts, rift zones and weak points need them. Reading a condition could throw, which can't happen any
// more, but in case that wasn't it: a crash in here switches these events off and the match goes on.
static bool bComplexCustomBroken = false;

static void SendFromPointers(UFortQuestManager* QuestManager, AActor* PlayerController, long long StatEvent,
    int32 Count, UObject* TargetObject, FGameplayTagContainer* TargetTags,
    FGameplayTagContainer* SourceTags, FGameplayTagContainer* ContextTags)
{
    QuestManager->SendStatEvent__Internal(PlayerController, StatEvent, Count, TargetObject,
        *TargetTags, *SourceTags, *ContextTags, nullptr, nullptr);
}

static bool SendWithFaultCheck(UFortQuestManager* QuestManager, AActor* PlayerController, long long StatEvent,
    int32 Count, UObject* TargetObject, FGameplayTagContainer* TargetTags,
    FGameplayTagContainer* SourceTags, FGameplayTagContainer* ContextTags)
{
    bool bWorked = false;
    ++GGuardedNativeCallDepth;
    __try
    {
        SendFromPointers(QuestManager, PlayerController, StatEvent, Count, TargetObject, TargetTags,
            SourceTags, ContextTags);
        bWorked = true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
    }
    --GGuardedNativeCallDepth;
    return bWorked;
}

static void SendGuarded(UFortQuestManager* QuestManager, AActor* PlayerController, long long StatEvent,
    int32 Count, UObject* TargetObject, FGameplayTagContainer* TargetTags,
    FGameplayTagContainer* SourceTags, FGameplayTagContainer* ContextTags)
{
    if (VersionInfo.FortniteVersion >= 12 || StatEvent != EFortQuestObjectiveStatEvent::GetComplexCustom())
        return SendFromPointers(QuestManager, PlayerController, StatEvent, Count, TargetObject, TargetTags,
            SourceTags, ContextTags);

    if (bComplexCustomBroken)
        return;

    const int Depth = GChallengeDepth;
    if (!SendWithFaultCheck(QuestManager, PlayerController, StatEvent, Count, TargetObject, TargetTags,
        SourceTags, ContextTags))
    {
        GChallengeDepth = Depth;
        bComplexCustomBroken = true;
        QuestReporter::Log("A rift, rift zone or weak point challenge crashed, so those are off until the server restarts");
    }
}

void UFortQuestManager::SendStatEvent(AActor* PlayerController, long long StatEvent, int32 Count,
    bool bAllowQueueStatEvent, UObject* TargetObject, FGameplayTagContainer TargetTags,
    FGameplayTagContainer AdditionalSourceTags, bool* QuestActive, bool* QuestCompleted)
{
    if ((bHasQueueStatEvent && !bAllowQueueStatEvent) || !this ||
        !IsQuestStatDispatchReady(PlayerController, StatEvent, false))
        return;

    FGameplayTagContainer PlayerSourceTags;
    FGameplayTagContainer ContextTags;

    GetSourceAndContextTags(&PlayerSourceTags, &ContextTags);

    printf("[QuestManager] SendStatEvent (Event: %lld)\n", StatEvent);

    auto GameMode = (AFortGameModeAthena*)UWorld::GetWorld()->AuthorityGameMode;
    auto GameState = (AFortGameStateAthena*)GameMode->GameState;

    auto Playlist = AFortGameMode::GetActivePlaylist(GameState);

    if (Playlist && Playlist->HasGameplayTagContainer())
        ContextTags.AppendTags(Playlist->GameplayTagContainer);
    FOwnedTags SourceTags(AdditionalSourceTags);
    SourceTags.Tags.AppendTags(PlayerSourceTags);

    SendGuarded(this, PlayerController, StatEvent, Count, TargetObject, &TargetTags,
        &SourceTags.Tags, &ContextTags);
}

static bool IsWeakPointEvent(long long StatEvent, const FGameplayTagContainer& SourceTags)
{
    static const auto WeakPointTag = MakeTag(L"Athena.Quests.HitWeakPoints");
    return StatEvent == EFortQuestObjectiveStatEvent::GetComplexCustom() && SourceTags.HasTag(WeakPointTag);
}

// Set once the game sends weak point hits itself, so that they don't count twice.
static bool bGameSendsWeakPoints = false;

void UFortQuestManager::SendWeakPointHit(AFortPlayerControllerAthena* PlayerController, UObject* TargetObject)
{
    if (bGameSendsWeakPoints)
        return;

    FOwnedTags SourceTags;
    SourceTags.Add(MakeTag(L"Athena.Quests.HitWeakPoints"));
    TrySendStatEvent(PlayerController, EFortQuestObjectiveStatEvent::GetComplexCustom(), 1, true,
        TargetObject, FGameplayTagContainer(), SourceTags.Tags);
}

void UFortQuestManager::SendEmote(AFortPlayerControllerAthena* PlayerController, UObject* Emote)
{
    static const auto SprayClass = FindClass("AthenaSprayItemDefinition");
    static const auto ToyClass = FindClass("AthenaToyItemDefinition");
    if (!IsLiveQuestObject(Emote) || (ToyClass && Emote->IsA(ToyClass)))
        return;

    auto Item = Emote->Cast<UFortItemDefinition>();
    FOwnedTags Tags(Item && Item->HasGameplayTags() ? Item->GameplayTags : FGameplayTagContainer());

    // Where challenges can be danced isn't in the game's files for every place, so the log says where this was.
    if (auto Pawn = GetPawn(PlayerController))
    {
        const auto Location = Pawn->K2_GetActorLocation();
        QuestReporter::Log(GetQuestPlayerName(PlayerController) + " danced at X=" +
            std::to_string((int)Location.X) + " Y=" + std::to_string((int)Location.Y) +
            " Z=" + std::to_string((int)Location.Z));
    }

    const bool bSpray = SprayClass && Emote->IsA(SprayClass);
    TrySendStatEvent(PlayerController, bSpray ? EFortQuestObjectiveStatEvent::GetSpray()
        : EFortQuestObjectiveStatEvent::GetEmote(), 1, true, nullptr, FGameplayTagContainer(),
        Tags.Tags);
}

// Whether something the game gave us is the name of a row in a table.
static bool IsRowHandle(const void* Pointer)
{
    if (!Pointer || !SDK::MemReadable((void*)Pointer, sizeof(FDataTableRowHandle)))
        return false;

    const auto Row = (const FDataTableRowHandle*)Pointer;
    return IsLiveQuestObject(Row->DataTable) && Row->DataTable->IsA<UDataTable>();
}

// The player behind a quest manager that the game gave us, and the quest manager with that player's battle
// royale challenges. The game's own props ask for the manager of the current mode, which isn't that one here.
static AFortPlayerControllerAthena* FindQuestPlayer(UFortQuestManager*& QuestManager)
{
    if (!IsLiveQuestObject(QuestManager))
        return nullptr;

    const UObject* Owner = QuestManager->GetPlayerControllerBP();
    auto PlayerController = IsLiveQuestObject(Owner)
        ? (AFortPlayerControllerAthena*)Owner->Cast<AFortPlayerControllerAthena>() : nullptr;

    auto World = UWorld::GetWorld();
    auto Driver = World ? (UNetDriver*)World->NetDriver : nullptr;
    if (!PlayerController && Driver)
    {
        for (auto& Connection : Driver->ClientConnections)
        {
            if (!Connection || !IsLiveQuestObject(Connection->PlayerController))
                continue;

            auto Player = (AFortPlayerControllerAthena*)Connection->PlayerController;
            for (int SubGame = 0; SubGame < 3 && !PlayerController; SubGame++)
            {
                if (Player->GetQuestManager(SubGame) == QuestManager)
                    PlayerController = Player;
            }
        }
    }
    if (!PlayerController)
        return nullptr;

    auto AthenaManager = PlayerController->GetQuestManager(1);
    if (IsLiveQuestObject(AthenaManager))
        QuestManager = AthenaManager;
    return PlayerController;
}

static void SendNamedRow(UFortQuestManager* QuestManager, const FDataTableRowHandle& Handle, int Count)
{
    auto PlayerController = FindQuestPlayer(QuestManager);
    const auto Row = FindStatRow(Handle);
    const std::string Name = Handle.RowName.ToString().c_str();
    if (!Row || !PlayerController || Count <= 0)
    {
        QuestReporter::Log("The game sent " + Name + (!Row ? ", which isn't in the table"
            : !PlayerController ? ", but it isn't known for which player" : ", with a count of 0"));
        return;
    }

    FGameplayTagContainer None{};
    const int Before = GProgressCount;
    GNamedRow = &Handle;
    QuestManager->SendStatEvent__Internal(PlayerController, Row->Type, Count, nullptr, None, None, None,
        nullptr, nullptr);
    GNamedRow = nullptr;
    QuestReporter::Log("The game sent " + Name + ", which counted for " + std::to_string(GProgressCount - Before) +
        " challenges");
}

// What this function takes differs between versions of the game, so it is read from the game.
struct FCustomStatParam
{
    bool bRow = false, bCount = false;
};
static std::vector<FCustomStatParam> CustomStatParams;

void SendCustomStatEvent(UObject* Context, FFrame& Stack)
{
    alignas(16) uint8 Row[64]{};
    int32 Count = 1;
    for (const auto& Param : CustomStatParams)
    {
        alignas(16) uint8 Other[64]{};
        Stack.StepCompiledIn(Param.bRow ? (void*)Row : Param.bCount ? (void*)&Count : (void*)Other);
    }
    Stack.IncrementCode();

    auto QuestManager = (UFortQuestManager*)Context;
    if (IsLiveQuestObject(QuestManager) && IsRowHandle(Row))
        SendNamedRow(QuestManager, *(FDataTableRowHandle*)Row, Count);
}

static void HookCustomStatEvent()
{
    auto Function = UFortQuestManager::GetDefaultObj()->GetFunction("SendCustomStatEvent");
    std::string Names;
    bool bHasRow = false, bFits = true;
    if (Function)
    {
        for (auto& Param : Function->GetParamsNamed().NameOffsetMap)
        {
            const std::string Name = Param.Name.c_str();
            Names += " " + Name;
            CustomStatParams.push_back({ !bHasRow && Param.ElementSize == sizeof(FDataTableRowHandle),
                Name.find("Count") != std::string::npos });
            bHasRow |= CustomStatParams.back().bRow;
            bFits &= Param.ElementSize <= 64;
        }
    }
    bHasRow &= bFits;

    QuestReporter::Log(bHasRow ? "Time trials are followed (" + Names.substr(1) + ")"
        : "Time trials can't be followed:" + (Names.empty() ? " no such function" : Names));
    if (bHasRow)
        Utils::ExecHook(Function, SendCustomStatEvent);
}

bool UFortQuestManager::KnowsPlaces()
{
    return !GSpots.empty() && GSpotsWorld == UWorld::GetWorld();
}

bool bHasQuestActive = false;
bool bHasQuestCompleted = false;
void SendComplexCustomStatEvent(UObject* Context, FFrame& Stack)
{
    UObject* TargetObject;
    FGameplayTagContainer AdditionalSourceTags;
    FGameplayTagContainer TargetTags;
    bool* QuestActive = nullptr;
    bool* QuestCompleted = nullptr;
    int32 Count;

    Stack.StepCompiledIn(&TargetObject);
    Stack.StepCompiledIn(&AdditionalSourceTags);
    Stack.StepCompiledIn(&TargetTags);
    if (bHasQuestActive)
        QuestActive = &Stack.StepCompiledInRef<bool>();
    if (bHasQuestCompleted)
        QuestCompleted = &Stack.StepCompiledInRef<bool>();
    Stack.StepCompiledIn(&Count);
    Stack.IncrementCode();
    auto QuestManager = (UFortQuestManager*)Context;

    auto PlayerController = FindQuestPlayer(QuestManager);
    if (!PlayerController)
        return;

    if (IsWeakPointEvent(EFortQuestObjectiveStatEvent::GetComplexCustom(), AdditionalSourceTags))
        bGameSendsWeakPoints = true;
    QuestManager->SendStatEvent(PlayerController, EFortQuestObjectiveStatEvent::GetComplexCustom(),
        Count, false, TargetObject, TargetTags, AdditionalSourceTags);
}

void QueueStatEvent(UFortQuestManager* QuestManager, uint8_t InType, UObject* InTargetObject,
    FGameplayTagContainer* InTargetTags, FGameplayTagContainer* InSourceTags,
    FGameplayTagContainer* InContextTags, void* InObjectiveStat, FName InObjectiveBackendName,
    int InCount)
{
    if (!QuestManager || !InTargetTags || !InSourceTags || !InContextTags)
        return;

    if (InType == EFortQuestObjectiveStatEvent::GetCustom())
    {
        if (IsRowHandle(InObjectiveStat))
            SendNamedRow(QuestManager, *(FDataTableRowHandle*)InObjectiveStat, InCount);
        return;
    }

    auto GameMode = (AFortGameModeAthena*)UWorld::GetWorld()->AuthorityGameMode;
    auto GameState = (AFortGameStateAthena*)GameMode->GameState;

    auto Playlist = AFortGameMode::GetActivePlaylist(GameState);

    if (Playlist && Playlist->HasGameplayTagContainer())
        (*InContextTags).AppendTags(Playlist->GameplayTagContainer);

    if (IsWeakPointEvent(InType, *InSourceTags))
        bGameSendsWeakPoints = true;

    SendGuarded(QuestManager, QuestManager->GetPlayerControllerBP(), InType, InCount, InTargetObject,
        InTargetTags, InSourceTags, InContextTags);
}

// Something a player damaged this frame. Its tags are kept, because it can be gone when we look again.
struct FDamagedBuilding
{
    TWeakObjectPtr<AFortPlayerControllerAthena> PlayerController;
    TWeakObjectPtr<ABuildingSMActor> Building;
    std::unique_ptr<FOwnedTags> Tags;
    std::string Name;
};
static std::vector<FDamagedBuilding> GDamagedBuildings;
static std::unordered_set<std::string> GDestroyedNames; // already in the log
static std::unordered_set<uint64> GDestroyedBuildings; // each one counts once

void UFortQuestManager::WatchDamaged(AFortPlayerControllerAthena* PlayerController, ABuildingSMActor* Building)
{
    if (bHasQueueStatEvent || GUI::gsStatus.load(std::memory_order_acquire) != StartedMatch ||
        !IsLiveQuestObject(PlayerController) || !IsLiveQuestObject(Building))
        return;

    // What players build isn't a prop, and taking down the own wall is no challenge.
    if (Building->bPlayerPlaced)
        return;

    // Every pellet of a shotgun is a hit.
    for (const auto& Damaged : GDamagedBuildings)
    {
        if (Damaged.Building.Get() == Building)
            return;
    }

    auto Interface = (IGameplayTagAssetInterface*)Building->GetInterface(IGameplayTagAssetInterface::StaticClass());
    if (!Interface)
        return;

    FDamagedBuilding Damaged{ PlayerController, Building, std::make_unique<FOwnedTags>(),
        Building->Class->Name.ToString().c_str() };
    auto GetOwnedGameplayTags = (void(*)(IGameplayTagAssetInterface*, FGameplayTagContainer*))Interface->Vft[0x2];
    GetOwnedGameplayTags(Interface, &Damaged.Tags->Tags);
    GDamagedBuildings.push_back(std::move(Damaged));
}

// Whether a player still has a challenge about something with these tags. Trees and walls go down all the
// time, and sending an event for each of them would be slow.
static bool HasDestroyChallenge(AFortPlayerControllerAthena* PlayerController, const FGameplayTagContainer& Tags)
{
    auto QuestManager = PlayerController->GetQuestManager(1);
    if (!IsLiveQuestObject(QuestManager))
        return false;

    const auto Destroy = EFortQuestObjectiveStatEvent::GetDestroy();
    for (auto Quest : QuestManager->CurrentQuests)
    {
        if (!Quest || !Quest->ItemDefinition || !CanUseStatEvent(Quest->ItemDefinition, Destroy) ||
            !IsLiveQuestObject(Quest) || !IsLiveQuestObject(Quest->ItemDefinition))
            continue;

        for (int i = 0; i < Quest->ItemDefinition->Objectives.Num(); i++)
        {
            auto& Objective = Quest->ItemDefinition->Objectives.Get(i, FFortMcpQuestObjectiveInfo::Size());
            if (!Objective.ObjectiveStatHandle.RowName.IsValid() || !IsLiveQuestObject(Objective.ObjectiveStatHandle.DataTable))
                return true; // the challenge itself has the tags, so let the event decide

            const auto Row = FindStatRow(Objective.ObjectiveStatHandle);
            if (Row && Row->Type == Destroy && Tags.HasAll(Row->TargetTagContainer) && !Quest->HasCompletedQuest())
                return true;
        }
    }
    return false;
}

static void SendDestroyed()
{
    if (GDamagedBuildings.empty())
        return;

    std::vector<FDamagedBuilding> DamagedBuildings;
    DamagedBuildings.swap(GDamagedBuildings);

    for (const auto& Damaged : DamagedBuildings)
    {
        auto PlayerController = Damaged.PlayerController.Get();
        if (!IsLiveQuestObject(PlayerController))
            continue;

        auto Building = Damaged.Building.Get();
        const bool bStillThere = IsLiveQuestObject(Building);
        if (bStillThere && !(Building->HasbDestroyed() && Building->bDestroyed) && Building->GetHealth() > 0)
            continue;

        // It stays around a little longer and can still be hit.
        if (!GDestroyedBuildings.insert(((uint64)(uint32)Damaged.Building.ObjectIndex << 32) |
            (uint32)Damaged.Building.ObjectSerialNumber).second)
            continue;

        const auto& Tags = Damaged.Tags->Tags;
        const bool bWanted = HasDestroyChallenge(PlayerController, Tags);
        const int Before = GProgressCount;
        if (bWanted)
            UFortQuestManager::TrySendStatEvent(PlayerController, EFortQuestObjectiveStatEvent::GetDestroy(), 1, true,
                bStillThere ? Building : nullptr, Tags);

        // Each kind once, and everything a challenge is about.
        if (!GDestroyedNames.insert(Damaged.Name).second && !bWanted)
            continue;

        std::string Names;
        for (int i = 0; i < Tags.GameplayTags.Num(); i++)
            Names += (i ? ", " : "") + std::string(Tags.GameplayTags.Get(i, FGameplayTag::Size()).TagName.ToString().c_str());
        std::string Outfit = "unknown";
        if (PlayerController->HasCosmeticLoadoutPC())
        {
            const UObject* Character = PlayerController->CosmeticLoadoutPC.Character;
            if (IsLiveQuestObject(Character))
                Outfit = Character->Name.ToString().c_str();
        }
        QuestReporter::Log(GetQuestPlayerName(PlayerController) + " destroyed " + Damaged.Name + " (" +
            (Names.empty() ? "no tags" : Names) + ") as " + Outfit + ", counted for " +
            std::to_string(GProgressCount - Before) + " challenges");
    }
}

// The game's own damage, trap, marker and other events weren't found in this version, so these send them.

// The tags of something in the world.
static void AddTagsOf(FOwnedTags& Tags, AActor* Actor)
{
    auto Interface = IsLiveQuestObject(Actor)
        ? (IGameplayTagAssetInterface*)Actor->GetInterface(IGameplayTagAssetInterface::StaticClass()) : nullptr;
    if (!Interface)
        return;

    FOwnedTags Owned;
    auto GetOwnedGameplayTags = (void(*)(IGameplayTagAssetInterface*, FGameplayTagContainer*))Interface->Vft[0x2];
    GetOwnedGameplayTags(Interface, &Owned.Tags);
    Tags.Tags.AppendTags(Owned.Tags);
}

static void AddTagsOf(FOwnedTags& Tags, const UObject* ItemDefinition)
{
    auto Item = IsLiveQuestObject(ItemDefinition) ? ItemDefinition->Cast<UFortItemDefinition>() : nullptr;
    if (Item && Item->HasGameplayTags())
        Tags.Tags.AppendTags(Item->GameplayTags);
}

static std::string GetTagNames(const FGameplayTagContainer& Tags)
{
    std::string Names;
    for (int i = 0; i < Tags.GameplayTags.Num(); i++)
        Names += (i ? ", " : "") + std::string(Tags.GameplayTags.Get(i, FGameplayTag::Size()).TagName.ToString().c_str());
    return Names.empty() ? "no tags" : Names;
}

static bool HasSameTags(const FGameplayTagContainer& A, const FGameplayTagContainer& B)
{
    return A.GameplayTags.Num() == B.GameplayTags.Num() && A.HasAll(B);
}

// What is in the log already, so that it says every kind of thing once.
static std::unordered_set<std::string> GLoggedEvents;

static void SendAndLog(AFortPlayerControllerAthena* PlayerController, long long StatEvent, int32 Count, UObject* Target,
    const FGameplayTagContainer& TargetTags, const FGameplayTagContainer& SourceTags, const std::string& What)
{
    const int Before = GProgressCount;
    UFortQuestManager::TrySendStatEvent(PlayerController, StatEvent, Count, true, Target, TargetTags, SourceTags);

    std::string Text = What + " (" + GetTagNames(TargetTags) + ")";
    if (SourceTags.GameplayTags.Num() > 0)
        Text += " with " + GetTagNames(SourceTags);
    if (GLoggedEvents.size() < 300 && GLoggedEvents.insert(Text).second)
        QuestReporter::Log(GetQuestPlayerName(PlayerController) + " " + Text + ", counted for " +
            std::to_string(GProgressCount - Before) + " challenges");
}

static bool IsMatchOn()
{
    return !bHasQueueStatEvent && GUI::gsStatus.load(std::memory_order_acquire) == StartedMatch;
}

// ---- damage ----

// Damage that wasn't sent yet. Every pellet and bullet is a hit, and an event for each would be slow.
struct FDamage
{
    TWeakObjectPtr<AFortPlayerControllerAthena> PlayerController;
    TWeakObjectPtr<AFortPlayerPawnAthena> Victim;
    bool bPlayer = false;
    double Amount = 0;
    std::unique_ptr<FOwnedTags> TargetTags, SourceTags;
};
static std::vector<FDamage> GDamage;
static double GNextDamageMs = 0;

// Everyone in the match, with how much each attacker had done to them when it was last looked at.
struct FVictim
{
    TWeakObjectPtr<AFortPlayerPawnAthena> Pawn;
    std::unordered_map<AActor*, long long> Done;
    float Health = 0;
};
static std::unordered_map<AFortPlayerPawnAthena*, FVictim> GVictims;

static void AddDamage(FDamage&& Damage)
{
    for (auto& Known : GDamage)
    {
        if (Known.PlayerController.Get() == Damage.PlayerController.Get() && Known.bPlayer == Damage.bPlayer &&
            Known.Victim.Get() == Damage.Victim.Get() && HasSameTags(Known.TargetTags->Tags, Damage.TargetTags->Tags) &&
            HasSameTags(Known.SourceTags->Tags, Damage.SourceTags->Tags))
        {
            Known.Amount += Damage.Amount;
            return;
        }
    }
    GDamage.push_back(std::move(Damage));
}

// The player behind what did the damage, or nullptr for bots, falling and the storm.
static AFortPlayerControllerAthena* GetAttacker(AActor* Causer)
{
    for (int i = 0; i < 3 && IsLiveQuestObject(Causer); i++)
    {
        if (auto PlayerController = Causer->Cast<AFortPlayerControllerAthena>())
            return GetQuestPlayerName(PlayerController).empty() ? nullptr : PlayerController;

        auto Pawn = Causer->Cast<AFortPlayerPawnAthena>();
        Causer = Pawn ? Pawn->Controller : Causer->Owner;
    }
    return nullptr;
}

static int GetTeam(AFortPlayerControllerAthena* PlayerController)
{
    auto PlayerState = GetQuestPlayerState(PlayerController);
    return PlayerState && PlayerState->HasTeamIndex() ? PlayerState->TeamIndex : -1;
}

static void AddWeaponTags(FOwnedTags& Tags, AActor* Weapon)
{
    auto Held = IsLiveQuestObject(Weapon) ? Weapon->Cast<AFortWeapon>() : nullptr;
    if (Held)
        AddTagsOf(Tags, (const UObject*)Held->WeaponData);
}

// The weapon behind a hit, for challenges that want a certain kind. The game's own tags don't always say it.
static void AddMissingWeaponTags(FOwnedTags& Tags, AFortPlayerControllerAthena* PlayerController, AActor* Causer)
{
    const std::string Names = GetTagNames(Tags.Tags);
    const auto Has = [&](const char* Part) { return Names.find(Part) != std::string::npos; };
    if (Has("Weapon.") || Has("weapon."))
        return;

    if (IsLiveQuestObject(Causer) && Causer->Cast<AFortWeapon>())
    {
        AddWeaponTags(Tags, Causer);
        return;
    }

    // These hurt without the weapon in the player's hands.
    if (Has("Trap") || Has("Vehicle") || Has("Explosive"))
        return;
    if (auto Pawn = GetPawn(PlayerController))
        AddWeaponTags(Tags, Pawn->CurrentWeapon);
}

static void AddPlayerDamage(AFortPlayerControllerAthena* PlayerController, AFortPlayerPawnAthena* Victim,
    long long Amount, const FGameplayTagContainer& SourceTags, AActor* Causer)
{
    auto VictimState = Victim->PlayerState && IsLiveQuestObject(Victim->PlayerState)
        ? Victim->PlayerState->Cast<AFortPlayerStateAthena>() : nullptr;
    const int Team = GetTeam(PlayerController);
    if (GetPawn(PlayerController) == Victim || (VictimState && VictimState->HasTeamIndex() && VictimState->TeamIndex == Team))
        return;

    FDamage Damage{ PlayerController, Victim, true, (double)Amount, std::make_unique<FOwnedTags>(),
        std::make_unique<FOwnedTags>(SourceTags) };
    AddTagsOf(*Damage.TargetTags, (AActor*)Victim);

    // The event looks at where the attacker is. Where the other one is has to be known now, before they are gone.
    static const auto InsideSafeZoneTag = MakeTag(L"Gameplay.InsideSafeZone");
    static const auto GlidingTag = MakeTag(L"Quest.Metadata.IsGliding");
    Damage.TargetTags->AddPlaces(Victim);
    if (!IsInStorm(Victim))
        Damage.TargetTags->Add(InsideSafeZoneTag);
    if (Victim->HasbIsParachuteOpen() && Victim->bIsParachuteOpen)
        Damage.TargetTags->Add(GlidingTag);

    AddMissingWeaponTags(*Damage.SourceTags, PlayerController, Causer);

    // Challenges to hit someone from above or below. A floor is 384 high, so half of one is more than a jump on a box.
    static const auto AboveTag = MakeTag(L"DamageDone.Above");
    static const auto BelowTag = MakeTag(L"DamageDone.Below");
    auto Pawn = GetPawn(PlayerController);
    if (Pawn && !Damage.SourceTags->Tags.HasTag(AboveTag) && !Damage.SourceTags->Tags.HasTag(BelowTag))
    {
        const double Higher = Pawn->K2_GetActorLocation().Z - Victim->K2_GetActorLocation().Z;
        if (std::abs(Higher) >= 192)
            Damage.SourceTags->Add(Higher > 0 ? AboveTag : BelowTag);
    }
    AddDamage(std::move(Damage));
}

// The game keeps a list with every pawn of who damaged it, how much and with what.
static void CollectDamage()
{
    if (!UFortQuestManager::CanReadDamage())
        return;

    for (auto It = GVictims.begin(); It != GVictims.end();)
    {
        auto& Victim = It->second;
        auto Pawn = Victim.Pawn.Get();
        if (!IsLiveQuestObject(Pawn))
        {
            It = GVictims.erase(It);
            continue;
        }
        ++It;

        std::unordered_map<AActor*, long long> Done;
        auto& Damagers = Pawn->Damagers;
        for (int i = 0; i < Damagers.Num(); i++)
            Done[Damagers[i].DamageCauser] += (std::max)(0, Damagers[i].DamageAmount);

        for (const auto& [Causer, Amount] : Done)
        {
            const auto Known = Victim.Done.find(Causer);
            const long long Added = Amount - (Known == Victim.Done.end() ? 0 : Known->second);
            if (Added <= 0 || Added > 10000)
                continue;

            auto PlayerController = GetAttacker(Causer);
            if (!PlayerController)
                continue;

            // The last one in the list has the tags of the last hit.
            for (int i = Damagers.Num() - 1; i >= 0; i--)
            {
                if (Damagers[i].DamageCauser == Causer)
                {
                    AddPlayerDamage(PlayerController, Pawn, Added, Damagers[i].SourceTags, Causer);
                    break;
                }
            }
        }

        // To see in the log if that list isn't what it seems to be.
        const float Health = Pawn->GetHealth() + Pawn->GetShield();
        static bool bLoggedLoss = false;
        if (!bLoggedLoss && Damagers.Num() == 0 && Health < Victim.Health - 1 && !IsInStorm(Pawn))
        {
            bLoggedLoss = true;
            QuestReporter::Log("Someone lost " + std::to_string((int)(Victim.Health - Health)) +
                " health and the game doesn't say through whom (normal for falling)");
        }
        Victim.Health = Health;
        Victim.Done = std::move(Done);
    }
}

static void FindVictims()
{
    for (auto PlayerState : GetOthersAlive(nullptr))
    {
        auto Controller = PlayerState->Owner;
        auto PlayerController = IsLiveQuestObject(Controller) ? Controller->Cast<AFortPlayerControllerAthena>() : nullptr;
        auto Pawn = PlayerController ? GetPawn(PlayerController) : nullptr;
        if (!Pawn || (GVictims.contains(Pawn) && GVictims[Pawn].Pawn.Get() == Pawn))
            continue;

        FVictim Victim{ Pawn };
        Victim.Health = Pawn->GetHealth() + Pawn->GetShield();
        if (UFortQuestManager::CanReadDamage())
        {
            // From before it was looked at, such as on the starting island.
            for (int i = 0; i < Pawn->Damagers.Num(); i++)
                Victim.Done[Pawn->Damagers[i].DamageCauser] += (std::max)(0, Pawn->Damagers[i].DamageAmount);
        }
        GVictims[Pawn] = std::move(Victim);
    }
}

bool UFortQuestManager::CanReadDamage()
{
    static const bool bCanRead = []
        {
            auto Struct = FindObject<UStruct>(L"/Script/FortniteGame.DamagerInfo");
            const bool bSame = AFortPlayerPawnAthena::GetDefaultObj()->HasDamagers() &&
                (!Struct || Struct->GetPropertiesSize() == sizeof(FDamagerInfo));
            QuestReporter::Log(bSame ? "Damage is read from the game's list of who damaged whom"
                : "The game's list of who damaged whom looks different, so damage doesn't count");
            return bSame;
        }();
    return bCanRead && !bHasQueueStatEvent;
}

void UFortQuestManager::AddStructureDamage(AFortPlayerControllerAthena* PlayerController, ABuildingSMActor* Building,
    float Amount, const FGameplayTagContainer& DamageTags, AActor* Weapon)
{
    if (!IsMatchOn() || !IsLiveQuestObject(PlayerController) || !IsLiveQuestObject(Building) || !Building->bPlayerPlaced)
        return;

    // Only what opponents built.
    const int Team = GetTeam(PlayerController);
    if ((Building->HasTeamIndex() && Building->TeamIndex == Team) || (Building->HasTeam() && Building->Team == Team))
        return;

    const double Done = (std::min)(Amount, Building->GetHealth());
    if (!(Done > 0) || GetQuestPlayerName(PlayerController).empty())
        return;

    static const auto BuildingTag = MakeTag(L"DamageDone.Building");
    FDamage Damage{ PlayerController, nullptr, false, Done, std::make_unique<FOwnedTags>(),
        std::make_unique<FOwnedTags>(DamageTags) };
    AddTagsOf(*Damage.TargetTags, (AActor*)Building);
    AddWeaponTags(*Damage.SourceTags, Weapon);
    Damage.SourceTags->Add(BuildingTag);
    AddDamage(std::move(Damage));
}

static void SendDamage(bool bNow)
{
    if (GDamage.empty() || (!bNow && GetTimeMs() < GNextDamageMs))
        return;
    GNextDamageMs = GetTimeMs() + 500;

    std::vector<FDamage> All;
    All.swap(GDamage);
    for (auto& Damage : All)
    {
        auto PlayerController = Damage.PlayerController.Get();
        const int Amount = (int)std::lround(Damage.Amount);
        if (!IsLiveQuestObject(PlayerController) || Amount <= 0)
            continue;

        auto Victim = Damage.Victim.Get();
        SendAndLog(PlayerController, EFortQuestObjectiveStatEvent::GetDamage(), Amount,
            IsLiveQuestObject(Victim) ? Victim : nullptr, Damage.TargetTags->Tags, Damage.SourceTags->Tags,
            Damage.bPlayer ? "damaged a player" : "damaged a structure");
        if (!Damage.bPlayer || !EFortQuestObjectiveStatEvent::HasSquadDamage())
            continue;

        // Squad challenges count what everyone in the squad does.
        const int Team = GetTeam(PlayerController);
        for (auto& Connection : ((UNetDriver*)UWorld::GetWorld()->NetDriver)->ClientConnections)
        {
            auto Member = Connection ? (AFortPlayerControllerAthena*)Connection->PlayerController : nullptr;
            if (IsLiveQuestObject(Member) && (Member == PlayerController || (Team >= 0 && GetTeam(Member) == Team)))
                UFortQuestManager::TrySendStatEvent(Member, EFortQuestObjectiveStatEvent::GetSquadDamage(), Amount, true,
                    nullptr, Damage.TargetTags->Tags);
        }
    }
}

// ---- supply drops in the air ----

// Whether one is still coming down shows a moment later.
struct FDropDamage
{
    TWeakObjectPtr<AFortPlayerControllerAthena> PlayerController;
    TWeakObjectPtr<AActor> Drop;
    double Z = 0, Amount = 0, CheckMs = 0;
};
static std::vector<FDropDamage> GDropDamage;

void UFortQuestManager::AddDropDamage(AFortPlayerControllerAthena* PlayerController, AActor* Drop, float Amount)
{
    if (!IsMatchOn() || !(Amount > 0) || !IsLiveQuestObject(PlayerController) || !IsLiveQuestObject(Drop) ||
        std::string(Drop->Class->Name.ToString().c_str()).find("SupplyDrop") == std::string::npos ||
        GetQuestPlayerName(PlayerController).empty())
        return;

    for (auto& Known : GDropDamage)
    {
        if (Known.PlayerController.Get() == PlayerController && Known.Drop.Get() == Drop)
        {
            Known.Amount += Amount;
            return;
        }
    }
    GDropDamage.push_back({ PlayerController, Drop, (double)Drop->K2_GetActorLocation().Z, (double)Amount, GetTimeMs() + 400 });
}

static void SendDropDamage()
{
    static const auto FallingTag = MakeTag(L"Athena.Quests.SupplyDropIsFalling");
    for (size_t i = 0; i < GDropDamage.size();)
    {
        if (GetTimeMs() < GDropDamage[i].CheckMs)
        {
            i++;
            continue;
        }

        const auto Damage = GDropDamage[i];
        GDropDamage.erase(GDropDamage.begin() + i);
        auto PlayerController = Damage.PlayerController.Get();
        auto Drop = Damage.Drop.Get();
        if (!IsLiveQuestObject(PlayerController))
            continue;

        FOwnedTags TargetTags, SourceTags;
        if (IsLiveQuestObject(Drop))
        {
            AddTagsOf(TargetTags, Drop);
            if (Damage.Z - Drop->K2_GetActorLocation().Z < 5 && !TargetTags.Tags.HasTag(FallingTag))
                continue;
        }
        TargetTags.Add(FallingTag);
        SendAndLog(PlayerController, EFortQuestObjectiveStatEvent::GetDamage(), (int)std::lround(Damage.Amount), nullptr,
            TargetTags.Tags, SourceTags.Tags, "damaged a falling supply drop");
    }
}

// ---- the horde at Retail Row ----

struct FHordeMember
{
    TWeakObjectPtr<AActor> Pawn;
    TWeakObjectPtr<AFortPlayerControllerAthena> LastAttacker;
    std::unordered_map<AActor*, long long> Done;
    double LastHitMs = 0;
};
static std::unordered_map<AActor*, FHordeMember> GHorde;

static bool CanReadHorde()
{
    static const bool bCanRead = []
        {
            // The list of who damaged whom has to be one that every pawn has, not only players.
            auto PawnClass = FindClass("FortPawn");
            return FindClass("FortAIPawn") && PawnClass && PawnClass->GetProperty("Damagers");
        }();
    return bCanRead && UFortQuestManager::CanReadDamage();
}

static void SendHordeKill(AFortPlayerControllerAthena* PlayerController, AActor* Pawn)
{
    static const auto HordeTag = MakeTag(L"Pawn.Athena.NPC.Deimos");
    if (!IsLiveQuestObject(PlayerController))
        return;

    FOwnedTags TargetTags, SourceTags;
    TargetTags.Add(HordeTag);
    if (auto Own = GetPawn(PlayerController))
        AddWeaponTags(SourceTags, Own->CurrentWeapon);
    SendAndLog(PlayerController, EFortQuestObjectiveStatEvent::GetKill(), 1, IsLiveQuestObject(Pawn) ? Pawn : nullptr,
        TargetTags.Tags, SourceTags.Tags, "eliminated a member of the horde");
}

static void WatchHorde()
{
    static double NextSearchMs = 0;
    if (!CanReadHorde())
        return;

    if (GetTimeMs() >= NextSearchMs)
    {
        NextSearchMs = GetTimeMs() + 1000;
        static const auto HordeTag = MakeTag(L"Pawn.Athena.NPC.Deimos");
        static const auto PawnClass = FindClass("FortAIPawn");
        TArray<AActor*> Pawns;
        Utils::GetAll(PawnClass, Pawns);
        for (int i = 0; i < Pawns.Num(); i++)
        {
            auto Pawn = Pawns[i];
            if (!IsLiveQuestObject(Pawn) || (GHorde.contains(Pawn) && GHorde[Pawn].Pawn.Get() == Pawn))
                continue;

            FOwnedTags Tags;
            AddTagsOf(Tags, Pawn);
            if (!Tags.Tags.HasTag(HordeTag) || ((AFortPlayerPawnAthena*)Pawn)->GetHealth() <= 0)
                continue;

            if (GHorde.empty())
                QuestReporter::Log("The horde is here: " + std::string(Pawn->Class->Name.ToString().c_str()));
            GHorde[Pawn] = FHordeMember{ Pawn };
        }
        if (Pawns.Num() > 0)
            Pawns.Free();
    }

    for (auto It = GHorde.begin(); It != GHorde.end();)
    {
        auto& Member = It->second;
        auto Pawn = Member.Pawn.Get();
        const bool bGone = !IsLiveQuestObject(Pawn);
        if (!bGone)
        {
            auto& Damagers = ((AFortPlayerPawnAthena*)Pawn)->Damagers;
            for (int i = 0; i < Damagers.Num(); i++)
            {
                auto& Done = Member.Done[Damagers[i].DamageCauser];
                if (Damagers[i].DamageAmount <= Done)
                    continue;

                Done = Damagers[i].DamageAmount;
                if (auto PlayerController = GetAttacker(Damagers[i].DamageCauser))
                {
                    Member.LastAttacker = PlayerController;
                    Member.LastHitMs = GetTimeMs();
                }
            }
        }

        if (!bGone && ((AFortPlayerPawnAthena*)Pawn)->GetHealth() > 0)
        {
            ++It;
            continue;
        }

        // They also go away without anyone, such as when their rift is destroyed.
        auto PlayerController = GetTimeMs() - Member.LastHitMs < 2000 ? Member.LastAttacker.Get() : nullptr;
        It = GHorde.erase(It);
        SendHordeKill(PlayerController, bGone ? nullptr : Pawn);
    }
}

// ---- reviving, traps and markers ----

void UFortQuestManager::SendRevive(AActor* Reviver, AFortPlayerPawnAthena* Revived)
{
    if (!IsMatchOn() || !IsLiveQuestObject(Reviver) || !IsLiveQuestObject(Revived))
        return;

    auto PlayerController = Reviver->Cast<AFortPlayerControllerAthena>();
    if (!PlayerController || GetPawn(PlayerController) == Revived || GetQuestPlayerName(PlayerController).empty())
        return;

    // One revive can be noticed in two places.
    static std::unordered_map<AFortPlayerPawnAthena*, double> LastMs;
    const double Now = GetTimeMs();
    if (LastMs.contains(Revived) && Now - LastMs[Revived] < 6000)
        return;
    LastMs[Revived] = Now;

    FOwnedTags TargetTags;
    AddTagsOf(TargetTags, (AActor*)Revived);
    SendAndLog(PlayerController, EFortQuestObjectiveStatEvent::GetRevivePlayer(), 1, Revived, TargetTags.Tags, {},
        "revived a player");
}

void UFortQuestManager::SendTrap(AFortPlayerControllerAthena* PlayerController, const UObject* ItemDefinition, AActor* Trap)
{
    if (!IsMatchOn() || !IsLiveQuestObject(PlayerController))
        return;

    FOwnedTags TargetTags;
    AddTagsOf(TargetTags, ItemDefinition);
    AddTagsOf(TargetTags, Trap);
    SendAndLog(PlayerController, EFortQuestObjectiveStatEvent::GetPlaceTrap(), 1, IsLiveQuestObject(Trap) ? Trap : nullptr,
        TargetTags.Tags, {}, "placed a trap");
}

// An object that a marker request points to, whatever kind of pointer it is.
static UObject* GetMarked(const UStruct* Struct, uint8* Request, const char* Name)
{
    const auto Prop = Struct->GetProperty(Name);
    if (!Prop || GetFromOffset<uint32>(Prop, Offsets::ElementSize) != sizeof(void*))
        return nullptr;

    const auto Offset = GetFromOffset<uint32>(Prop, Offsets::Offset_Internal);
    const std::string Kind = VersionInfo.FortniteVersion < 12.10 ? Prop->Class->Name.ToString().c_str() : "";
    auto Object = Kind.find("Weak") != std::string::npos
        ? (UObject*)GetFromOffset<TWeakObjectPtr<UObject>>(Request, Offset).Get()
        : GetFromOffset<UObject*>(Request, Offset);
    return IsLiveQuestObject(Object) ? Object : nullptr;
}

void UFortQuestManager::SendMarker(AFortPlayerControllerAthena* PlayerController, uint8* Request)
{
    if (!IsMatchOn() || !Request || !IsLiveQuestObject(PlayerController))
        return;

    static auto Struct = FindObject<UStruct>(L"/Script/FortniteGame.FortClientMarkerRequest");
    if (!Struct)
        return;

    auto Marked = GetMarked(Struct, Request, "MarkedActor");
    auto Definition = GetMarked(Struct, Request, "ItemDefinition");
    auto Actor = Marked ? Marked->Cast<AActor>() : nullptr;
    if (auto Pickup = Actor ? Actor->Cast<AFortPickupAthena>() : nullptr)
        Definition = (UObject*)Pickup->PrimaryPickupItemEntry.ItemDefinition;

    if (!Actor && !IsLiveQuestObject(Definition))
    {
        // Just a spot on the ground, or this version calls it something else.
        static bool bLogged = false;
        if (!bLogged && VersionInfo.FortniteVersion < 12.10)
        {
            bLogged = true;
            std::string Names;
            int Guard = 0;
            for (const UField* Prop = Struct->GetChildren(); Prop && Guard++ < 50; Prop = Prop->GetNext())
                Names += (Names.empty() ? "" : ", ") + std::string(Prop->GetName().ToString().c_str());
            QuestReporter::Log("A marker without an item. It has " + Names);
        }
        return;
    }

    FOwnedTags TargetTags;
    AddTagsOf(TargetTags, Actor);
    AddTagsOf(TargetTags, (const UObject*)Definition);
    if (auto Item = IsLiveQuestObject(Definition) ? Definition->Cast<UFortItemDefinition>() : nullptr)
    {
        static const FGameplayTag Rarities[] = { MakeTag(L"Rarity.Common"), MakeTag(L"Rarity.Uncommon"),
            MakeTag(L"Rarity.Rare"), MakeTag(L"Rarity.VeryRare"), MakeTag(L"Rarity.SuperRare") };
        if (Item->HasRarity() && Item->Rarity < std::size(Rarities))
            TargetTags.Add(Rarities[Item->Rarity]);
    }
    SendAndLog(PlayerController, EFortQuestObjectiveStatEvent::GetAthenaMarker(), 1, Actor, TargetTags.Tags, {}, "marked something");
}

// ---- throwing and using items ----

// Holding a grenade already starts its ability. It is thrown once there is one less of it.
struct FUsedItem
{
    TWeakObjectPtr<AFortPlayerControllerAthena> PlayerController;
    FGuid Guid;
    int Count = 0;
    double UntilMs = 0;
    std::unique_ptr<FOwnedTags> Tags;
};
static std::vector<FUsedItem> GUsedItems;

// How many of an item a player has. Items are gone from the list after the last one.
static int CountItem(AFortPlayerControllerAthena* PlayerController, FGuid Guid)
{
    auto Inventory = PlayerController->WorldInventory;
    if (!IsLiveQuestObject(Inventory))
        return 0;

    auto& Entries = Inventory->Inventory.ReplicatedEntries;
    for (int i = 0; i < Entries.Num(); i++)
    {
        auto& Entry = Entries.Get(i, FFortItemEntry::Size());
        if (Entry.ItemGuid == Guid)
            return Entry.Count;
    }
    return 0;
}

void UFortQuestManager::WatchAbility(UObject* Owner, UFortGameplayAbility* Ability, UObject* SourceObject)
{
    if (!IsMatchOn() || !IsLiveQuestObject(Owner) || !IsLiveQuestObject(Ability))
        return;

    // Abilities belong to the player state.
    auto PlayerState = Owner->Cast<AFortPlayerStateAthena>();
    auto Pawn = PlayerState ? nullptr : Owner->Cast<AFortPlayerPawnAthena>();
    auto Controller = PlayerState ? PlayerState->Owner : Pawn ? Pawn->Controller : nullptr;
    auto PlayerController = IsLiveQuestObject(Controller) ? Controller->Cast<AFortPlayerControllerAthena>() : nullptr;
    if (!PlayerController)
        return;

    auto Tags = std::make_unique<FOwnedTags>();
    if (Ability->HasAbilityTags())
        Tags->Tags.AppendTags(Ability->AbilityTags);
    AddWeaponTags(*Tags, (AActor*)(IsLiveQuestObject(SourceObject) ? SourceObject->Cast<AFortWeapon>() : nullptr));

    bool bCounts = false;
    for (int i = 0; i < Tags->Tags.GameplayTags.Num() && !bCounts; i++)
        bCounts = std::string(Tags->Tags.GameplayTags.Get(i, FGameplayTag::Size()).TagName.ToString().c_str())
            .starts_with("Athena.Quests.Ability");

    auto Weapon = IsLiveQuestObject(SourceObject) ? SourceObject->Cast<AFortWeapon>() : nullptr;
    if (!bCounts)
    {
        // To find out where the tag is if it isn't in one of those places.
        const std::string Name = Ability->Class->Name.ToString().c_str();
        if ((Name.find("Grenade") != std::string::npos || Name.find("Throw") != std::string::npos ||
            Name.find("Consum") != std::string::npos) && GLoggedEvents.insert(Name).second)
            QuestReporter::Log(GetQuestPlayerName(PlayerController) + " used " + Name + " (" + GetTagNames(Tags->Tags) +
                "), which no challenge can count");
        return;
    }

    const int Count = Weapon ? CountItem(PlayerController, Weapon->ItemEntryGuid) : 0;
    if (Count <= 0 || (PlayerController->HasbInfiniteAmmo() && PlayerController->bInfiniteAmmo))
    {
        SendAndLog(PlayerController, EFortQuestObjectiveStatEvent::GetAbility(), 1, nullptr, Tags->Tags, {}, "used an item");
        return;
    }

    for (auto& Used : GUsedItems)
    {
        if (Used.PlayerController.Get() == PlayerController && Used.Guid == Weapon->ItemEntryGuid)
        {
            Used.UntilMs = GetTimeMs() + 15000;
            return;
        }
    }
    GUsedItems.push_back({ PlayerController, Weapon->ItemEntryGuid, Count, GetTimeMs() + 15000, std::move(Tags) });
}

static void SendUsedItems()
{
    for (size_t i = 0; i < GUsedItems.size();)
    {
        auto& Used = GUsedItems[i];
        auto PlayerController = Used.PlayerController.Get();
        const bool bLive = IsLiveQuestObject(PlayerController);
        const int Count = bLive ? CountItem(PlayerController, Used.Guid) : 0;
        if (bLive && Count >= Used.Count && GetTimeMs() < Used.UntilMs)
        {
            i++;
            continue;
        }

        if (bLive && Count < Used.Count)
            SendAndLog(PlayerController, EFortQuestObjectiveStatEvent::GetAbility(), Used.Count - Count, nullptr,
                Used.Tags->Tags, {}, "used an item");
        GUsedItems.erase(GUsedItems.begin() + i);
    }
}

// Who already got the events for the end of their match.
static std::unordered_set<std::string> GFinishedPlayers;

// When the bus left, to know how long someone was in the match.
static double GMatchStartMs = 0;

static QuestReporter::FMatch GetMatch(AFortPlayerControllerAthena* PlayerController)
{
    QuestReporter::FMatch Match;
    double Placement = 0;
    if (GetQuestNumber("Athena.Rank", PlayerController, nullptr, Placement))
        Match.Placement = (int)Placement;
    if (GMatchStartMs > 0)
        Match.Seconds = (int)((GetTimeMs() - GMatchStartMs) / 1000);

    auto PlayerState = GetQuestPlayerState(PlayerController);
    if (!PlayerState)
        return Match;

    Match.Eliminations = (std::max)(0, (int)PlayerState->GetEffectiveKillScore());

    for (auto& Connection : ((UNetDriver*)UWorld::GetWorld()->NetDriver)->ClientConnections)
    {
        auto Other = Connection ? GetQuestPlayerState(Connection->PlayerController) : nullptr;
        if (!Other || Other == PlayerState || Other->TeamIndex != PlayerState->TeamIndex || Other->SquadId != PlayerState->SquadId)
            continue;

        const std::string Name = GetQuestPlayerName((AFortPlayerControllerAthena*)Connection->PlayerController);
        if (!Name.empty())
            Match.Squad.push_back(Name);
    }
    return Match;
}

void UFortQuestManager::SaveProgress(AFortPlayerControllerAthena* PlayerController)
{
    const std::string PlayerName = GetQuestPlayerName(PlayerController);
    if (PlayerName.empty())
        return;

    // The hit that ended the match counts too.
    if (!bHasQueueStatEvent)
    {
        CollectDamage();
        SendDamage(true);
    }

    // The game sends these itself if its own events are used.
    if (!bHasQueueStatEvent && GFinishedPlayers.insert(PlayerName).second)
    {
        double Outlived = 0;
        if (GetQuestNumber("Athena.Outlived", PlayerController, nullptr, Outlived) && Outlived >= 1)
            TrySendStatEvent(PlayerController, EFortQuestObjectiveStatEvent::GetAthenaOutlive(), (int)Outlived, true);
        TrySendStatEvent(PlayerController, EFortQuestObjectiveStatEvent::GetAthenaRank(), 1, true);
    }
    QuestReporter::Save(PlayerName, GetMatch(PlayerController));
}

// What a player does without the server getting an event for it.
struct FWatchedPlayer
{
    AFortPlayerPawnAthena* Pawn = nullptr;
    float Health = 0, Shield = 0;
    double Healed = 0, Shielded = 0, NextHealMs = 0;
    bool bInAir = false;
    std::vector<FGameplayTag> Visited;
};

static void SendHealing(AFortPlayerControllerAthena* PlayerController, AFortPlayerPawnAthena* Pawn,
    const wchar_t* TagName, double& Amount)
{
    const int Count = (int)Amount;
    if (Count <= 0)
        return;

    Amount -= Count;
    FOwnedTags TargetTags;
    TargetTags.Add(MakeTag(TagName));
    UFortQuestManager::TrySendStatEvent(PlayerController, EFortQuestObjectiveStatEvent::GetHeal(), Count,
        true, Pawn, TargetTags.Tags);
}

static void WatchPlayer(AFortPlayerControllerAthena* PlayerController, FWatchedPlayer& Watched)
{
    auto Pawn = GetPawn(PlayerController);
    if (!Pawn)
        return;

    const float Health = Pawn->GetHealth(), Shield = Pawn->GetShield();
    // Being revived or respawning isn't healing.
    const bool bDown = Pawn->HasbIsDBNO() && Pawn->bIsDBNO;
    if (!bHasQueueStatEvent && Watched.Pawn == Pawn && !bDown && Watched.Health > 0)
    {
        Watched.Healed += (std::max)(0.f, Health - Watched.Health);
        Watched.Shielded += (std::max)(0.f, Shield - Watched.Shield);
        // Slow healing would send an event for every point.
        if (GetTimeMs() >= Watched.NextHealMs && (std::max)(Watched.Healed, Watched.Shielded) >= 1)
        {
            Watched.NextHealMs = GetTimeMs() + 1000;
            SendHealing(PlayerController, Pawn, L"Trait.Restoration.Health", Watched.Healed);
            SendHealing(PlayerController, Pawn, L"Trait.Restoration.Shields", Watched.Shielded);
        }
    }

    const bool bInAir = (Pawn->HasbIsSkydiving() && Pawn->bIsSkydiving) ||
        (Pawn->HasbIsSkydivingFromBus() && Pawn->bIsSkydivingFromBus) ||
        (Pawn->HasbIsParachuteOpen() && Pawn->bIsParachuteOpen);
    const bool bLanded = Watched.Pawn == Pawn && Watched.bInAir && !bInAir && !bDown;
    Watched.bInAir = bInAir;
    Watched.Pawn = Pawn;
    Watched.Health = bDown ? 0.f : Health;
    Watched.Shield = Shield;

    // Flying over a place isn't a visit.
    if (bInAir)
        return;

    if (bLanded && UFortQuestManager::KnowsPlaces())
    {
        const auto Location = Pawn->K2_GetActorLocation();
        QuestReporter::Log(GetQuestPlayerName(PlayerController) + " landed at X=" + std::to_string((int)Location.X) +
            " Y=" + std::to_string((int)Location.Y) + " Z=" + std::to_string((int)Location.Z));
        UFortQuestManager::TrySendStatEvent(PlayerController, EFortQuestObjectiveStatEvent::GetLand(), 1, true, Pawn);
    }

    std::string Names;
    for (const auto& Place : GetPlaces(Pawn))
    {
        const bool bKnown = std::any_of(Watched.Visited.begin(), Watched.Visited.end(),
            [&](const FGameplayTag& Tag) { return Tag.TagName == Place.TagName; });
        if (bKnown)
            continue;

        Watched.Visited.push_back(Place);
        Names += (Names.empty() ? "" : ", ") + std::string(Place.TagName.ToString().c_str());
    }

    if (!Names.empty())
    {
        QuestReporter::Log(GetQuestPlayerName(PlayerController) + " is at " + Names);
        UFortQuestManager::TrySendStatEvent(PlayerController, EFortQuestObjectiveStatEvent::GetVisit(), 1,
            true, Pawn);
    }
}

void UFortQuestManager::TickProgress(UWorld* World, UNetDriver* Driver)
{
    static UWorld* LastWorld = nullptr;
    static bool bWasEnded = false;
    static double LastTickMs = 0, NextSaveMs = 0;
    static double NextWatchMs = 0;
    static double NextLandmarksMs = 0;
    static int LandmarkReads = 0;
    static int SlowFrames = 0;
    static bool bPickedHotSpot = false;
    static std::unordered_map<UObject*, FWatchedPlayer> WatchedPlayers;

    const double Now = GetTimeMs();
    const double FrameMs = LastTickMs > 0 ? Now - LastTickMs : 0;
    const auto Status = GUI::gsStatus.load(std::memory_order_acquire);
    LastTickMs = Now;

    // A new match: what nobody played out is gone.
    if (World != LastWorld || (bWasEnded && Status != Ended))
    {
        QuestReporter::StartMatch();
        GFinishedPlayers.clear();
        GMostAlive = 0;
        GMatchStartMs = 0;
        GDamagedBuildings.clear();
        GDestroyedNames.clear();
        GDestroyedBuildings.clear();
        GDamage.clear();
        GVictims.clear();
        GDropDamage.clear();
        GHorde.clear();
        GHotSpots.clear();
        bPickedHotSpot = false;
        GUsedItems.clear();
        GLoggedEvents.clear();
        WatchedPlayers.clear();
        GLockedQuests.clear();
        GLandmarks.clear();
        NextLandmarksMs = 0;
        LandmarkReads = 0;
        ReadSpots(World);
    }
    LastWorld = World;
    bWasEnded = Status == Ended;

    if (Status == StartedMatch && GMatchStartMs <= 0)
        GMatchStartMs = Now;

    if (!bPickedHotSpot && (Status == Joinable || Status == StartedMatch) && AFortGameMode::IsMatchDataReady(World))
        bPickedHotSpot = PickHotSpots(World, Status == StartedMatch);

    // The server aims for 30 frames a second, so 33 ms each.
    if (Status == StartedMatch && FrameMs > 60 && SlowFrames < 500)
    {
        SlowFrames++;
        QuestReporter::Log("Slow frame: " + std::to_string((int)FrameMs) + " ms, of which " +
            std::to_string((int)GChallengeMs) + " ms for " + std::to_string(GChallengeEvents) +
            " challenge events (places and tags " + std::to_string((int)GTagsMs) + ", accolades " + std::to_string((int)GAccoladeMs) + ", updating challenges " +
            std::to_string((int)GProgressMs) + ")");
    }
    GChallengeMs = 0;
    GTagsMs = 0;
    GAccoladeMs = 0;
    GProgressMs = 0;
    GChallengeEvents = 0;

    SendDestroyed();
    if (Status == StartedMatch || Status == Ended)
    {
        CollectDamage();
        SendDamage(Status == Ended);
        SendDropDamage();
        SendUsedItems();
    }

    if (Status == StartedMatch && Now >= NextWatchMs)
    {
        NextWatchMs = Now + 250;
        GMostAlive = (std::max)(GMostAlive, (int)GetOthersAlive(nullptr).size());
        FindVictims();

        // Once more if the map wasn't ready before.
        static UWorld* LastTriedWorld = nullptr;
        if (GSpots.empty() && LastTriedWorld != World)
        {
            LastTriedWorld = World;
            ReadSpots(World);
        }

        WatchHorde();

        // Again a little later, for parts of the map that weren't loaded yet.
        if (LandmarkReads < 2 && Now >= NextLandmarksMs)
        {
            LandmarkReads++;
            NextLandmarksMs = Now + 40000;
            ReadLandmarks(World);
        }

        for (auto& Connection : Driver->ClientConnections)
        {
            if (Connection && IsLiveQuestObject(Connection->PlayerController))
                WatchPlayer((AFortPlayerControllerAthena*)Connection->PlayerController,
                    WatchedPlayers[Connection->PlayerController]);
        }
    }

    // Everyone who is still there when the match ends has played it out.
    if (Status == Ended && Now >= NextSaveMs)
    {
        NextSaveMs = Now + 1000;
        for (auto& Connection : Driver->ClientConnections)
        {
            if (Connection && Connection->PlayerController)
                SaveProgress((AFortPlayerControllerAthena*)Connection->PlayerController);
        }
    }
}

void UFortQuestManager::PostLoadHook()
{
    auto QueueStatEventAddr = FindQueueStatEvent();

    bHasQueueStatEvent = QueueStatEventAddr != 0;
    QuestReporter::Log(bHasQueueStatEvent ? "The game's own challenge events are used"
        : "The game's own challenge events were not found, so only Magnesium's are used");
    Utils::Hook(QueueStatEventAddr, QueueStatEvent);
    HookCustomStatEvent();
    Utils::ExecHook(UFortKismetLibrary::GetDefaultObj()->GetFunction("IsActorWithinGoldenPOI"),
        IsActorWithinGoldenPOI, IsActorWithinGoldenPOIOG);

    if (!bHasQueueStatEvent)
    {
        auto SendComplexCustomStatEventFn = GetDefaultObj()->GetFunction("SendComplexCustomStatEvent");

        if (SendComplexCustomStatEventFn)
            for (auto& Param : SendComplexCustomStatEventFn->GetParamsNamed().NameOffsetMap)
            {
                if (Param.Name == "QuestActive")
                    bHasQuestActive = true;
                else if (Param.Name == "QuestCompleted")
                    bHasQuestCompleted = true;
            }

        Utils::ExecHook(SendComplexCustomStatEventFn, SendComplexCustomStatEvent);
    }
}
