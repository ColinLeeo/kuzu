#include "planner/subplans_table.h"

#include "main/client_context.h"

using namespace kuzu::binder;

namespace kuzu {
namespace planner {
namespace {

uint64_t readPositiveEnv(const std::string& name, uint64_t defaultValue) {
    auto value = main::ClientContext::getEnvVariable(name);
    if (value.empty()) {
        return defaultValue;
    }
    try {
        auto parsed = std::stoull(value);
        return parsed == 0 ? defaultValue : parsed;
    } catch (const std::exception&) {
        return defaultValue;
    }
}

uint64_t getPlansPerFactorizationCode() {
    static const auto value = readPositiveEnv("KUZU_PLANS_PER_FACTORIZATION_CODE", 1);
    return value;
}

uint64_t getMaxPlansPerSubgraph(uint64_t defaultValue) {
    static const auto value = readPositiveEnv("KUZU_MAX_PLANS_PER_SUBGRAPH", defaultValue);
    return value;
}

bool useLegacyK1Retention() {
    static const auto plansPerCode = readPositiveEnv("KUZU_PLANS_PER_FACTORIZATION_CODE", 1);
    static const auto maxPlans = main::ClientContext::getEnvVariable("KUZU_MAX_PLANS_PER_SUBGRAPH");
    static const auto disableCapacity =
        main::ClientContext::getEnvVariable("KUZU_DISABLE_PLAN_CAPACITY") == "1";
    return plansPerCode == 1 && maxPlans.empty() && !disableCapacity;
}

} // namespace

std::string subplanAddDecisionToString(SubplanAddDecision decision) {
    switch (decision) {
    case SubplanAddDecision::ACCEPTED_NEW:
        return "accepted_new";
    case SubplanAddDecision::REPLACED:
        return "replaced";
    case SubplanAddDecision::REJECTED_HIGHER_COST:
        return "rejected_higher_cost";
    case SubplanAddDecision::REJECTED_PLAN_CAPACITY:
        return "rejected_plan_capacity";
    case SubplanAddDecision::REJECTED_SUBGRAPH_CAPACITY:
        return "rejected_subgraph_capacity";
    default:
        return "unknown";
    }
}

SubgraphPlans::SubgraphPlans(const kuzu::binder::SubqueryGraph& subqueryGraph) {
    for (auto i = 0u; i < subqueryGraph.queryGraph.getNumQueryNodes(); ++i) {
        if (subqueryGraph.queryNodesSelector[i]) {
            nodeIDsToEncode.push_back(subqueryGraph.queryGraph.getQueryNode(i)->getInternalID());
        }
    }
    maxCost = UINT64_MAX;
}

SubplanAddResult SubgraphPlans::addPlan(std::unique_ptr<LogicalPlan> plan) {
    SubplanAddResult result;
    result.inputCost = plan->getCost();
    result.planCountBefore = plans.size();
    // Diagnostic escape hatch; the default preserves Kuzu's native plan-capacity behavior.
    static const auto disablePlanCapacity =
        main::ClientContext::getEnvVariable("KUZU_DISABLE_PLAN_CAPACITY") == "1";
    const auto maxNumPlans = getMaxPlansPerSubgraph(MAX_NUM_PLANS);
    const auto plansPerCode = getPlansPerFactorizationCode();
    auto planCode = encodePlan(*plan);
    result.planCode = planCode.to_string();
    if (useLegacyK1Retention()) {
        // Keep the default path byte-for-byte equivalent to the original Kuzu retention
        // semantics. This intentionally preserves its > capacity boundary and maxCost update
        // order so K=1 remains a valid estimator-only control.
        if (plans.size() > MAX_NUM_PLANS) {
            result.decision = SubplanAddDecision::REJECTED_PLAN_CAPACITY;
            result.planCountAfter = plans.size();
            return result;
        }
        if (!encodedPlan2PlanIndices.contains(planCode)) {
            encodedPlan2PlanIndices.insert(
                {planCode, {static_cast<common::idx_t>(plans.size())}});
            if (maxCost == UINT64_MAX || plan->getCost() > maxCost) {
                maxCost = plan->getCost();
            }
            plans.push_back(std::move(plan));
            result.decision = SubplanAddDecision::ACCEPTED_NEW;
        } else {
            auto planIdx = encodedPlan2PlanIndices.at(planCode)[0];
            result.existingCost = plans[planIdx]->getCost();
            if (plan->getCost() < plans[planIdx]->getCost()) {
                if (plans[planIdx]->getCost() == maxCost) {
                    maxCost = 0;
                    for (auto& retainedPlan : plans) {
                        if (retainedPlan->getCost() > maxCost) {
                            maxCost = retainedPlan->getCost();
                        }
                    }
                }
                plans[planIdx] = std::move(plan);
                result.decision = SubplanAddDecision::REPLACED;
            } else {
                result.decision = SubplanAddDecision::REJECTED_HIGHER_COST;
            }
        }
        result.planCountAfter = plans.size();
        return result;
    }
    if (!encodedPlan2PlanIndices.contains(planCode)) {
        if (!disablePlanCapacity && plans.size() >= maxNumPlans) {
            result.decision = SubplanAddDecision::REJECTED_PLAN_CAPACITY;
            result.planCountAfter = plans.size();
            return result;
        }
        encodedPlan2PlanIndices.insert({planCode, {static_cast<common::idx_t>(plans.size())}});
        if (maxCost == UINT64_MAX || plan->getCost() > maxCost) { // update max cost
            maxCost = plan->getCost();
        }
        plans.push_back(std::move(plan));
        result.decision = SubplanAddDecision::ACCEPTED_NEW;
    } else {
        auto& planIndices = encodedPlan2PlanIndices.at(planCode);
        common::idx_t worstPlanIdx = planIndices[0];
        for (auto planIdx : planIndices) {
            if (plans[planIdx]->getCost() > plans[worstPlanIdx]->getCost()) {
                worstPlanIdx = planIdx;
            }
        }
        result.existingCost = plans[worstPlanIdx]->getCost();
        if (planIndices.size() < plansPerCode) {
            if (!disablePlanCapacity && plans.size() >= maxNumPlans) {
                result.decision = SubplanAddDecision::REJECTED_PLAN_CAPACITY;
                result.planCountAfter = plans.size();
                return result;
            }
            planIndices.push_back(static_cast<common::idx_t>(plans.size()));
            if (maxCost == UINT64_MAX || plan->getCost() > maxCost) {
                maxCost = plan->getCost();
            }
            plans.push_back(std::move(plan));
            result.decision = SubplanAddDecision::ACCEPTED_NEW;
        } else if (plan->getCost() < plans[worstPlanIdx]->getCost()) {
            plans[worstPlanIdx] = std::move(plan);
            recomputeMaxCost();
            result.decision = SubplanAddDecision::REPLACED;
        } else {
            result.decision = SubplanAddDecision::REJECTED_HIGHER_COST;
        }
    }
    result.planCountAfter = plans.size();
    return result;
}

void SubgraphPlans::recomputeMaxCost() {
    maxCost = 0;
    for (auto& plan : plans) {
        if (plan->getCost() > maxCost) {
            maxCost = plan->getCost();
        }
    }
    if (plans.empty()) {
        maxCost = UINT64_MAX;
    }
}

std::bitset<MAX_NUM_QUERY_VARIABLES> SubgraphPlans::encodePlan(const LogicalPlan& plan) {
    auto schema = plan.getSchema();
    std::bitset<MAX_NUM_QUERY_VARIABLES> result;
    result.reset();
    for (auto i = 0u; i < nodeIDsToEncode.size(); ++i) {
        result[i] = schema->getGroup(schema->getGroupPos(*nodeIDsToEncode[i]))->isFlat();
    }
    return result;
}

std::vector<SubqueryGraph> DPLevel::getSubqueryGraphs() {
    std::vector<SubqueryGraph> result;
    for (auto& [subGraph, _] : subgraph2Plans) {
        result.push_back(subGraph);
    }
    return result;
}

SubplanAddResult DPLevel::addPlan(const kuzu::binder::SubqueryGraph& subqueryGraph,
    std::unique_ptr<LogicalPlan> plan) {
    if (subgraph2Plans.size() > MAX_NUM_SUBGRAPH) {
        SubplanAddResult result;
        result.decision = SubplanAddDecision::REJECTED_SUBGRAPH_CAPACITY;
        result.inputCost = plan->getCost();
        return result;
    }
    if (!contains(subqueryGraph)) {
        subgraph2Plans.insert({subqueryGraph, std::make_unique<SubgraphPlans>(subqueryGraph)});
    }
    return subgraph2Plans.at(subqueryGraph)->addPlan(std::move(plan));
}

void SubPlansTable::resize(uint32_t newSize) {
    auto prevSize = dpLevels.size();
    dpLevels.resize(newSize);
    for (auto i = prevSize; i < newSize; ++i) {
        dpLevels[i] = std::make_unique<DPLevel>();
    }
}

uint64_t SubPlansTable::getMaxCost(const SubqueryGraph& subqueryGraph) const {
    return containSubgraphPlans(subqueryGraph) ?
               getDPLevel(subqueryGraph)->getSubgraphPlans(subqueryGraph)->getMaxCost() :
               UINT64_MAX;
}

bool SubPlansTable::containSubgraphPlans(const SubqueryGraph& subqueryGraph) const {
    return getDPLevel(subqueryGraph)->contains(subqueryGraph);
}

std::vector<std::unique_ptr<LogicalPlan>>& SubPlansTable::getSubgraphPlans(
    const SubqueryGraph& subqueryGraph) {
    auto dpLevel = getDPLevel(subqueryGraph);
    KU_ASSERT(dpLevel->contains(subqueryGraph));
    return dpLevel->getSubgraphPlans(subqueryGraph)->getPlans();
}

std::vector<SubqueryGraph> SubPlansTable::getSubqueryGraphs(uint32_t level) {
    return dpLevels[level]->getSubqueryGraphs();
}

SubplanAddResult SubPlansTable::addPlan(const SubqueryGraph& subqueryGraph,
    std::unique_ptr<LogicalPlan> plan) {
    auto dpLevel = getDPLevel(subqueryGraph);
    return dpLevel->addPlan(subqueryGraph, std::move(plan));
}

void SubPlansTable::clear() {
    for (auto& dpLevel : dpLevels) {
        dpLevel->clear();
    }
}

} // namespace planner
} // namespace kuzu
