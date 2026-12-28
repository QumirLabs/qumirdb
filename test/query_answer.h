#pragma once

#include <qdbd/messages.h>

#include <coroio/actors/actor.hpp>

#include <algorithm>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

namespace NQdb {
namespace NRemote {

// The client's side of a query actor's answer: fetches and confirms each part, as the router
// does, and gives the whole answer once its last part comes.
class TAnswerParts {
public:
    std::optional<TExecuteQueryResponse> Take(const NNet::NActors::TBlob& blob,
        const NNet::NActors::TActorContext::TPtr& ctx)
    {
        auto part = NNet::NActors::DeserializeNear<TExecuteQueryResponse>(blob);
        if (part.Progress) {
            Progress_.push_back(*part.Progress);
        }
        if (part.More) {
            Text_ += *part.Response;
            ctx->Send<TFetchQueryResult>(ctx->Sender(), TFetchQueryResult{});
            ctx->Send<TDataConfirm>(ctx->Sender(), TDataConfirm{.LastApplied = part.Seq});
            return std::nullopt;
        }
        if (part.Response) {
            part.Response = Text_ + *part.Response;
        }
        return part;
    }

    // The text of the parts so far.
    const std::string& Text() const {
        return Text_;
    }

    // The progress of the parts so far, for a query that asked for it.
    const std::vector<TQueryProgress>& Progress() const {
        return Progress_;
    }

private:
    std::string Text_;
    std::vector<TQueryProgress> Progress_;
};

// The lines of an answer's CSV after its header, sorted: a stream or a HOP has no order.
inline std::vector<std::string> SortedRows(const std::string& csv)
{
    std::vector<std::string> lines;
    std::istringstream input(csv);
    std::string line;
    std::getline(input, line);
    while (std::getline(input, line)) {
        lines.push_back(line);
    }
    std::ranges::sort(lines);
    return lines;
}

} // namespace NRemote
} // namespace NQdb
