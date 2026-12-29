#pragma once

#include <string>
#include <vector>

// Tells the Nexus backend about challenge progress, so it is still there after the match.
//
// Progress is kept here until the player has played the match out, and lost if they leave before.
// These only queue on the game thread. A worker thread sends what is saved as one request, and tries
// again until the backend has it.
namespace QuestReporter
{
    // How a match went for a player. The backend turns it into season XP.
    struct FMatch
    {
        int Placement = 0; // 0 if unknown
        int Eliminations = 0;
        int Seconds = 0; // in the match, from the bus on
        std::vector<std::string> Squad; // the others
    };

    // Count is what was added, not the total. Required is the objective's target.
    void Report(const std::string& PlayerName, const std::string& Quest,
        const std::string& Objective, int Count, int Required) noexcept;

    // The player has played the match out. What they still do in it is sent right away.
    void Save(const std::string& PlayerName, const FMatch& Match) noexcept;

    // Forgets what wasn't saved.
    void StartMatch() noexcept;

    // Writes a line to NexusQuests.log, next to the game's own logs.
    void Log(const std::string& Line) noexcept;
}
