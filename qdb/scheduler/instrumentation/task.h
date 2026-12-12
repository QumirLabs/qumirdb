#pragma once

#include <qdb/kernel/execution_context.h>
#include <qdb/scheduler/graph.h>
#include <qdb/scheduler/port.h>

#include <iosfwd>

namespace NQdb {
namespace NScheduler {

struct TLoweredPlan;

class TTaskInstrumentationSetup {
public:
    explicit TTaskInstrumentationSetup(TTaskNode& node);

    void Input(TInputPort& port);
    void Output(TOutputPort& port);
    TRowSetInstrumentation& Output(IConnection& connection);
    TOperatorInstrumentation& Counters();

private:
    TTaskNode& Node_;
};

// Preparation mutates only this graph, before a scheduler starts. The common
// Oz measurement kernel is emitted only when instrumentation is requested.
void EnableOperatorInstrumentation(TLoweredPlan& lowered);
void PrintOperatorInstrumentation(std::ostream& out, const TTaskGraph& graph);
ETaskResult ExecuteTask(TTaskNode& node, TExecutionContext& context);

} // namespace NScheduler
} // namespace NQdb
