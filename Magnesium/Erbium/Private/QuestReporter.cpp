#include "pch.h"
#include "../Public/QuestReporter.h"
#include "../../json.hpp"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace QuestReporter
{
    namespace
    {
        constexpr char kDefaultBackendUrl[] = "http://127.0.0.1:3551";
        constexpr DWORD kSendIntervalMs = 2000;
        constexpr DWORD kMaximumRetryDelayMs = 30000;

        struct FProgress
        {
            int Count = 0;
            int Required = 0;
        };

        // Player, quest, objective
        using FPending = std::map<std::tuple<std::string, std::string, std::string>, FProgress>;

        SRWLOCK GLock = SRWLOCK_INIT;
        FPending GHeld;    // until the player has played the match out
        FPending GPending; // to send
        std::map<std::string, FMatch> GPendingMatches; // to send, by player
        std::set<std::string> GSavedPlayers;
        std::vector<std::string> GLines;
        bool GWorkerStarted = false;
        HANDLE GSaved = nullptr;

        std::string ReadEnvironment(const char* Name)
        {
            char Value[1024]{};
            const DWORD Length = GetEnvironmentVariableA(Name, Value, sizeof(Value));

            return Length > 0 && Length < sizeof(Value) ? std::string(Value, Length) : std::string();
        }

        std::string GetBackendUrl()
        {
            std::string Url = ReadEnvironment("NEXUS_BACKEND_URL");
            if (Url.rfind("http://", 0) != 0 && Url.rfind("https://", 0) != 0)
                Url = kDefaultBackendUrl;

            while (Url.back() == '/')
                Url.pop_back();

            return Url;
        }

        // The launcher starts the server with a code from the backend, which only the two of them know.
        std::string GetServerKey()
        {
            constexpr char Name[] = "-AUTH_PASSWORD=";
            const std::string CommandLine = GetCommandLineA();
            const size_t Start = CommandLine.find(Name);
            if (Start == std::string::npos)
                return {};

            const size_t ValueStart = Start + sizeof(Name) - 1;
            const size_t End = CommandLine.find_first_of(" \"\t", ValueStart);

            return CommandLine.substr(ValueStart, End == std::string::npos ? End : End - ValueStart);
        }

        void WriteLines(const std::vector<std::string>& Lines)
        {
            static std::ofstream File(
                ReadEnvironment("LOCALAPPDATA") + "\\FortniteGame\\Saved\\Logs\\NexusQuests.log",
                std::ios::trunc);

            SYSTEMTIME Time{};
            GetLocalTime(&Time);
            char Stamp[16]{};
            snprintf(Stamp, sizeof(Stamp), "%02d:%02d:%02d ", (int)Time.wHour % 24, (int)Time.wMinute % 60,
                (int)Time.wSecond % 60);

            for (const auto& Line : Lines)
                File << Stamp << Line << '\n';
            File.flush();
        }

        size_t ReadResponse(char* Data, size_t Size, size_t Count, void* UserData)
        {
            auto& Response = *static_cast<std::string*>(UserData);
            if (Response.size() < 65536)
                Response.append(Data, Size * Count);

            return Size * Count;
        }

        // The status of the answer, or 0 without one.
        long Send(const std::string& Url, const std::string& Key, const std::string& Body, std::string& Response)
        {
            CURL* Curl = curl_easy_init();
            if (!Curl)
                return 0;

            curl_slist* Headers = curl_slist_append(nullptr, "Content-Type: application/json");
            Headers = curl_slist_append(Headers, ("X-Nexus-Server-Key: " + Key).c_str());

            curl_easy_setopt(Curl, CURLOPT_URL, (Url + "/server/api/quests").c_str());
            curl_easy_setopt(Curl, CURLOPT_HTTPHEADER, Headers);
            curl_easy_setopt(Curl, CURLOPT_POSTFIELDS, Body.c_str());
            curl_easy_setopt(Curl, CURLOPT_NOSIGNAL, 1L);
            curl_easy_setopt(Curl, CURLOPT_CONNECTTIMEOUT_MS, 2000L);
            curl_easy_setopt(Curl, CURLOPT_TIMEOUT_MS, 10000L);
            curl_easy_setopt(Curl, CURLOPT_NOPROXY, "127.0.0.1,localhost,::1");
            curl_easy_setopt(Curl, CURLOPT_WRITEFUNCTION, ReadResponse);
            curl_easy_setopt(Curl, CURLOPT_WRITEDATA, &Response);

            long Status = 0;
            const CURLcode Result = curl_easy_perform(Curl);
            if (Result == CURLE_OK)
                curl_easy_getinfo(Curl, CURLINFO_RESPONSE_CODE, &Status);
            else
                Response = curl_easy_strerror(Result);

            curl_slist_free_all(Headers);
            curl_easy_cleanup(Curl);
            return Status;
        }

        std::string BuildReport(const FPending& Batch, const std::map<std::string, FMatch>& Matches, const std::string& Id)
        {
            std::map<std::string, nlohmann::json> UpdatesByPlayer;
            for (const auto& [Key, Progress] : Batch)
            {
                const auto& [Player, Quest, Objective] = Key;
                UpdatesByPlayer[Player].push_back({ { "quest", Quest }, { "objective", Objective },
                    { "count", Progress.Count }, { "required", Progress.Required } });
            }

            // Someone without any progress still gets the XP for the match.
            for (const auto& [Player, Match] : Matches)
                UpdatesByPlayer.try_emplace(Player, nlohmann::json::array());

            nlohmann::json Players = nlohmann::json::array();
            for (const auto& [Player, Updates] : UpdatesByPlayer)
            {
                nlohmann::json Entry{ { "name", Player }, { "updates", Updates } };
                if (const auto Found = Matches.find(Player); Found != Matches.end())
                {
                    const FMatch& Match = Found->second;
                    Entry["match"] = { { "placement", Match.Placement }, { "eliminations", Match.Eliminations },
                        { "seconds", Match.Seconds }, { "squad", Match.Squad } };
                }
                Players.push_back(Entry);
            }

            // Names that aren't valid UTF-8 must not throw.
            return nlohmann::json{ { "id", Id }, { "players", Players } }
                .dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
        }

        void Run()
        {
            const std::string Url = GetBackendUrl();
            const std::string Key = GetServerKey();
            int ReportNumber = 0;

            // Stays the same until the backend has it. The id keeps it from counting twice.
            std::string Report;
            DWORD Delay = kSendIntervalMs;
            DWORD FailuresInARow = 0;

            WriteLines({ Key.empty()
                ? "This server wasn't started by the launcher, so challenge progress isn't saved."
                : "Challenge progress goes to " + Url });

            while (true)
            {
                // A save is sent at once, because the server can close soon after the match.
                WaitForSingleObject(GSaved, Delay);
                Delay = kSendIntervalMs;

                FPending Batch;
                std::map<std::string, FMatch> Matches;
                std::vector<std::string> Lines;
                AcquireSRWLockExclusive(&GLock);
                if (Report.empty())
                {
                    Batch.swap(GPending);
                    Matches.swap(GPendingMatches);
                }
                Lines.swap(GLines);
                ReleaseSRWLockExclusive(&GLock);

                if (!Key.empty())
                {
                    if (!Batch.empty() || !Matches.empty())
                        Report = BuildReport(Batch, Matches, std::to_string(++ReportNumber));

                    if (!Report.empty())
                    {
                        std::string Response;
                        const long Status = Send(Url, Key, Report, Response);
                        Lines.push_back("Backend: " + std::to_string(Status) + " " + Response);

                        // No answer, too many requests or a problem in the backend: try again later.
                        if (Status == 0 || Status == 429 || Status >= 500)
                            Delay = (std::min)(Delay * (++FailuresInARow + 1), kMaximumRetryDelayMs);
                        else
                        {
                            Report.clear();
                            FailuresInARow = 0;
                        }
                    }
                }

                if (!Lines.empty())
                    WriteLines(Lines);
            }
        }

        DWORD WINAPI WorkerMain(LPVOID)
        {
            try
            {
                Run();
            }
            catch (...)
            {
            }
            return 0;
        }

        // With the lock held.
        void StartWorker()
        {
            if (GWorkerStarted)
                return;

            if (!GSaved)
                GSaved = CreateEventA(nullptr, FALSE, FALSE, nullptr);
            if (!GSaved)
                return;

            HANDLE Thread = CreateThread(nullptr, 0, &WorkerMain, nullptr, 0, nullptr);
            if (!Thread)
                return;

            GWorkerStarted = true;
            CloseHandle(Thread);
        }

        template <typename T>
        void Queue(T&& Add) noexcept
        {
            AcquireSRWLockExclusive(&GLock);
            try
            {
                StartWorker();
                Add();
            }
            catch (...)
            {
            }
            ReleaseSRWLockExclusive(&GLock);
        }
    }

    void Report(const std::string& PlayerName, const std::string& Quest,
        const std::string& Objective, int Count, int Required) noexcept
    {
        Queue([&]
            {
                auto& Progress = (GSavedPlayers.contains(PlayerName) ? GPending : GHeld)[{ PlayerName, Quest, Objective }];
                Progress.Count += Count;
                Progress.Required = Required;

                GLines.push_back(PlayerName + ": " + Quest + ", " + Objective + " +" +
                    std::to_string(Count) + " (needs " + std::to_string(Required) + ")");
            });
    }

    void Save(const std::string& PlayerName, const FMatch& Match) noexcept
    {
        Queue([&]
            {
                if (!GSavedPlayers.insert(PlayerName).second)
                    return;

                int Count = 0;
                for (auto It = GHeld.begin(); It != GHeld.end();)
                {
                    if (std::get<0>(It->first) != PlayerName)
                    {
                        ++It;
                        continue;
                    }

                    auto& Progress = GPending[It->first];
                    Progress.Count += It->second.Count;
                    Progress.Required = It->second.Required;
                    It = GHeld.erase(It);
                    Count++;
                }

                GPendingMatches[PlayerName] = Match;

                GLines.push_back(PlayerName + " has played the match out, progress on " +
                    std::to_string(Count) + " challenges is being saved (place " + std::to_string(Match.Placement) +
                    ", " + std::to_string(Match.Eliminations) + " eliminations, " + std::to_string(Match.Seconds) +
                    " seconds)");
                if (GSaved)
                    SetEvent(GSaved);
            });
    }

    void StartMatch() noexcept
    {
        Queue([&]
            {
                GHeld.clear();
                GSavedPlayers.clear();
            });
    }

    void Log(const std::string& Line) noexcept
    {
        Queue([&]
            {
                GLines.push_back(Line);
            });
    }
}
