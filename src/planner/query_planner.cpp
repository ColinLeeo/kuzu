#include <algorithm>
#include <fstream>
#include <map>

#include "binder/query/bound_regular_query.h"
#include "common/exception/runtime.h"
#include "json.hpp"
#include "main/client_context.h"
#include "planner/join_order/join_order_util.h"
#include "planner/operator/logical_plan_util.h"
#include "planner/operator/logical_union.h"
#include "planner/planner.h"

using namespace kuzu::binder;
using namespace kuzu::common;

namespace kuzu {
namespace planner {

static std::vector<std::vector<std::unique_ptr<LogicalPlan>>> cartesianProductChildrenPlans(
    std::vector<std::vector<std::unique_ptr<LogicalPlan>>> childrenLogicalPlans) {
    std::vector<std::vector<std::unique_ptr<LogicalPlan>>> resultChildrenPlans;
    for (auto& childLogicalPlans : childrenLogicalPlans) {
        std::vector<std::vector<std::unique_ptr<LogicalPlan>>> curChildResultLogicalPlans;
        for (auto& childLogicalPlan : childLogicalPlans) {
            if (resultChildrenPlans.empty()) {
                std::vector<std::unique_ptr<LogicalPlan>> logicalPlans;
                logicalPlans.push_back(childLogicalPlan->shallowCopy());
                curChildResultLogicalPlans.push_back(std::move(logicalPlans));
            } else {
                for (auto& resultChildPlans : resultChildrenPlans) {
                    std::vector<std::unique_ptr<LogicalPlan>> logicalPlans;
                    logicalPlans.reserve(resultChildPlans.size());
                    for (auto& resultChildPlan : resultChildPlans) {
                        logicalPlans.push_back(resultChildPlan->shallowCopy());
                    }
                    logicalPlans.push_back(childLogicalPlan->shallowCopy());
                    curChildResultLogicalPlans.push_back(std::move(logicalPlans));
                }
            }
        }
        resultChildrenPlans = std::move(curChildResultLogicalPlans);
    }
    return resultChildrenPlans;
}

std::vector<std::unique_ptr<LogicalPlan>> Planner::planQuery(const BoundStatement& boundStatement) {
    std::vector<std::unique_ptr<LogicalPlan>> resultPlans;
    auto& regularQuery = (BoundRegularQuery&)boundStatement;
    if (usesSubgraphCardinality() && regularQuery.getNumSingleQueries() != 1) {
        throw RuntimeException("KUZU_SUBGRAPH_CARDINALITY_FILE does not support UNION queries.");
    }
    if (regularQuery.getNumSingleQueries() == 1) {
        resultPlans = planSingleQuery(regularQuery.getSingleQuery(0));
    } else {
        std::vector<std::vector<std::unique_ptr<LogicalPlan>>> childrenLogicalPlans(
            regularQuery.getNumSingleQueries());
        for (auto i = 0u; i < regularQuery.getNumSingleQueries(); i++) {
            childrenLogicalPlans[i] = planSingleQuery(regularQuery.getSingleQuery(i));
        }
        auto childrenPlans = cartesianProductChildrenPlans(std::move(childrenLogicalPlans));
        for (auto& childrenPlan : childrenPlans) {
            resultPlans.push_back(createUnionPlan(childrenPlan, regularQuery.getIsUnionAll(0)));
        }
    }
    return resultPlans;
}

static std::optional<uint64_t> getForcedPlanRank() {
    auto rankStr = main::ClientContext::getEnvVariable("KUZU_FORCE_PLAN_RANK");
    if (rankStr.empty()) {
        return std::nullopt;
    }
    size_t parsedLen = 0;
    uint64_t rank = 0;
    try {
        rank = std::stoull(rankStr, &parsedLen);
    } catch (const std::exception& e) {
        throw RuntimeException("Invalid KUZU_FORCE_PLAN_RANK '" + rankStr + "': " + e.what());
    }
    if (parsedLen != rankStr.size()) {
        throw RuntimeException("Invalid KUZU_FORCE_PLAN_RANK '" + rankStr + "'.");
    }
    return rank;
}

static std::vector<uint64_t> getPlanOrderByCost(
    const std::vector<std::unique_ptr<LogicalPlan>>& plans) {
    std::vector<uint64_t> order;
    order.reserve(plans.size());
    for (auto i = 0u; i < plans.size(); ++i) {
        order.push_back(i);
    }
    std::stable_sort(order.begin(), order.end(), [&plans](auto left, auto right) {
        return plans[left]->getCost() < plans[right]->getCost();
    });
    return order;
}

static void collectOperatorCounts(const std::shared_ptr<LogicalOperator>& op,
    std::map<std::string, uint64_t>& counts) {
    if (op == nullptr) {
        return;
    }
    counts[LogicalOperatorUtils::logicalOperatorTypeToString(op->getOperatorType())]++;
    for (auto i = 0u; i < op->getNumChildren(); ++i) {
        collectOperatorCounts(op->getChild(i), counts);
    }
}

void Planner::dumpPlanCandidates(const std::vector<std::unique_ptr<LogicalPlan>>& plans,
    const std::string& phase, std::optional<uint64_t> selectedRank) {
    if (planCandidateLogDir.empty() || plans.empty()) {
        return;
    }
    auto order = getPlanOrderByCost(plans);
    nlohmann::json candidates = nlohmann::json::array();
    for (uint64_t rank = 0; rank < order.size(); ++rank) {
        auto planIdx = order[rank];
        auto& plan = *plans[planIdx];
        std::map<std::string, uint64_t> operatorCounts;
        collectOperatorCounts(plan.getLastOperator(), operatorCounts);
        nlohmann::json counts = nlohmann::json::object();
        for (auto& [name, count] : operatorCounts) {
            counts[name] = count;
        }
        nlohmann::json candidate;
        candidate["rank"] = rank;
        candidate["plan_index"] = planIdx;
        candidate["cost"] = plan.getCost();
        candidate["cardinality"] = plan.getCardinality();
        candidate["full_cardinality"] =
            JoinOrderUtil::getFullyFlatCardinality(plan.getLastOperatorRef());
        candidate["external_cardinality"] = plan.hasExternalCardinality() ?
                                                nlohmann::json(plan.getExternalCardinality()) :
                                                nlohmann::json(nullptr);
        candidate["join_encoding"] = LogicalPlanUtil::encodeJoin(plan);
        candidate["operator_counts"] = std::move(counts);
        candidate["plan"] = plan.toString();
        candidates.push_back(std::move(candidate));
    }
    nlohmann::json out;
    out["phase"] = phase;
    out["selection_seq"] = planCandidateTraceSeq;
    out["plan_count"] = plans.size();
    out["selected_rank"] =
        selectedRank.has_value() ? nlohmann::json(selectedRank.value()) : nlohmann::json(nullptr);
    out["candidates"] = std::move(candidates);
    auto path = planCandidateLogDir + "/plan_candidates_" +
                std::to_string(planCandidateTraceSeq++) + "_" + phase + ".json";
    std::ofstream ofs(path);
    if (ofs.is_open()) {
        ofs << out.dump(2);
    }
}

std::unique_ptr<LogicalPlan> Planner::getBestPlan(std::vector<std::unique_ptr<LogicalPlan>> plans) {
    KU_ASSERT(!plans.empty());
    auto order = getPlanOrderByCost(plans);
    uint64_t selectedRank = 0;
    if (auto forcedRank = getForcedPlanRank(); forcedRank.has_value()) {
        if (forcedRank.value() >= order.size()) {
            throw RuntimeException(
                stringFormat("KUZU_FORCE_PLAN_RANK={} is out of range for {} candidate plans.",
                    forcedRank.value(), order.size()));
        }
        selectedRank = forcedRank.value();
    }
    dumpPlanCandidates(plans, "best_plan_selection", selectedRank);
    return std::move(plans[order[selectedRank]]);
}

std::unique_ptr<LogicalPlan> Planner::createUnionPlan(
    std::vector<std::unique_ptr<LogicalPlan>>& childrenPlans, bool isUnionAll) {
    KU_ASSERT(!childrenPlans.empty());
    auto plan = std::make_unique<LogicalPlan>();
    std::vector<std::shared_ptr<LogicalOperator>> children;
    children.reserve(childrenPlans.size());
    for (auto& childPlan : childrenPlans) {
        children.push_back(childPlan->getLastOperator());
    }
    // we compute the schema based on first child
    auto union_ = make_shared<LogicalUnion>(childrenPlans[0]->getSchema()->getExpressionsInScope(),
        std::move(children));
    for (auto i = 0u; i < childrenPlans.size(); ++i) {
        appendFlattens(union_->getGroupsPosToFlatten(i), *childrenPlans[i]);
        union_->setChild(i, childrenPlans[i]->getLastOperator());
    }
    union_->computeFactorizedSchema();
    plan->setLastOperator(union_);
    if (!isUnionAll) {
        appendDistinct(union_->getExpressionsToUnion(), *plan);
    }
    return plan;
}

std::vector<std::unique_ptr<LogicalPlan>> Planner::getInitialEmptyPlans() {
    std::vector<std::unique_ptr<LogicalPlan>> plans;
    plans.push_back(std::make_unique<LogicalPlan>());
    return plans;
}

expression_vector Planner::getProperties(const Expression& pattern) const {
    KU_ASSERT(pattern.expressionType == ExpressionType::PATTERN);
    return propertyExprCollection.getProperties(pattern);
}

JoinOrderEnumeratorContext Planner::enterNewContext() {
    auto prevContext = std::move(context);
    context = JoinOrderEnumeratorContext();
    return prevContext;
}

void Planner::exitContext(JoinOrderEnumeratorContext prevContext) {
    context = std::move(prevContext);
}

PropertyExprCollection Planner::enterNewPropertyExprCollection() {
    auto prevCollection = std::move(propertyExprCollection);
    propertyExprCollection = PropertyExprCollection();
    return prevCollection;
}

void Planner::exitPropertyExprCollection(PropertyExprCollection collection) {
    propertyExprCollection = std::move(collection);
}

} // namespace planner
} // namespace kuzu
