#pragma once

#include <charconv>
#include <string_view>

// Works out conditions from the challenge tables, such as
// "Target.Tags HasTag A.B && (Source.Tags HasTag C || Athena.Rank <= 10)".
//
// HasTag gets the container ("Target.Tags", ...) and the tag. GetNumber gets a name such as
// "Athena.Rank" and gives its value, or returns false if it isn't known. Text this doesn't know makes the
// condition false and leaves bUnderstood false. It never reads past the end and never throws.
template <typename HasTagType, typename GetNumberType>
class TQuestCondition
{
    std::string_view Text;
    HasTagType& HasTag;
    GetNumberType& GetNumber;
    int Depth = 0;

public:
    bool bUnderstood = true;

    TQuestCondition(std::string_view InText, HasTagType& InHasTag, GetNumberType& InGetNumber)
        : Text(InText), HasTag(InHasTag), GetNumber(InGetNumber)
    {
    }

    bool Evaluate()
    {
        const bool bResult = ParseAny();
        SkipSpaces();
        if (!Text.empty())
            bUnderstood = false;

        return bUnderstood && bResult;
    }

private:
    void SkipSpaces()
    {
        while (!Text.empty() && (unsigned char)Text.front() <= ' ')
            Text.remove_prefix(1);
    }

    bool Take(std::string_view Expected)
    {
        SkipSpaces();
        if (Text.substr(0, Expected.size()) != Expected)
            return false;

        Text.remove_prefix(Expected.size());
        return true;
    }

    std::string_view TakeWord()
    {
        SkipSpaces();
        size_t Length = 0;
        while (Length < Text.size() && (unsigned char)Text[Length] > ' ' &&
            std::string_view("()&|=<>!,").find(Text[Length]) == std::string_view::npos)
            Length++;

        const auto Word = Text.substr(0, Length);
        Text.remove_prefix(Length);
        return Word;
    }

    // Both sides are always read, so the text after them stays in step.
    bool ParseAny()
    {
        bool bResult = ParseAll();
        while (bUnderstood && Take("||"))
        {
            const bool bRight = ParseAll();
            bResult = bResult || bRight;
        }
        return bResult;
    }

    bool ParseAll()
    {
        bool bResult = ParseOne();
        while (bUnderstood && Take("&&"))
        {
            const bool bRight = ParseOne();
            bResult = bResult && bRight;
        }
        return bResult;
    }

    bool ParseOne()
    {
        if (++Depth > 32)
            return Fail();

        bool bResult = false;
        if (Take("!"))
            bResult = !ParseOne();
        else if (Take("("))
        {
            bResult = ParseAny();
            if (!Take(")"))
                Fail();
        }
        else
        {
            const auto Container = TakeWord();
            SkipSpaces();
            if (!Text.empty() && std::string_view("<>=!").find(Text.front()) != std::string_view::npos)
            {
                bResult = ParseNumber(Container);
                Depth--;
                return bResult;
            }

            const auto Check = TakeWord();
            const auto Tag = TakeWord();
            if (Tag.empty() || (Check != "HasTag" && Check != "MissingTag") ||
                (Container != "Target.Tags" && Container != "Source.Tags" && Container != "Context.Tags"))
                return Fail();

            bResult = HasTag(Container, Tag) == (Check == "HasTag");
        }

        Depth--;
        return bResult;
    }

    bool ParseNumber(std::string_view Name)
    {
        // The longer ones first, because "<" is also the start of "<=".
        const bool bLessEqual = Take("<="), bGreaterEqual = !bLessEqual && Take(">=");
        const bool bEqual = !bLessEqual && !bGreaterEqual && Take("==");
        const bool bNotEqual = !bLessEqual && !bGreaterEqual && !bEqual && Take("!=");
        const bool bOther = bLessEqual || bGreaterEqual || bEqual || bNotEqual;
        const bool bLess = !bOther && Take("<"), bGreater = !bOther && !bLess && Take(">");
        if (!bOther && !bLess && !bGreater)
            return Fail();

        const auto Word = TakeWord();
        double Limit = 0, Value = 0;
        const auto Read = std::from_chars(Word.data(), Word.data() + Word.size(), Limit);
        if (Word.empty() || Read.ec != std::errc() || Read.ptr != Word.data() + Word.size() ||
            !GetNumber(Name, Value))
            return Fail();

        return bLessEqual ? Value <= Limit : bGreaterEqual ? Value >= Limit : bEqual ? Value == Limit
            : bNotEqual ? Value != Limit : bLess ? Value < Limit : Value > Limit;
    }

    bool Fail()
    {
        bUnderstood = false;
        return false;
    }
};
