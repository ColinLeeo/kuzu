#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <set>

#include "binder/expression_visitor.h"
#include "common/enums/join_type.h"
#include "common/enums/rel_direction.h"
#include "common/exception/runtime.h"
#include "common/utils.h"
#include "json.hpp"
#include "main/client_context.h"
#include "planner/join_order/cardinality_hijack.h"
#include "planner/join_order/cost_model.h"
#include "planner/join_order/join_order_util.h"
#include "planner/join_order/join_plan_solver.h"
#include "planner/join_order/join_tree_constructor.h"
#include "planner/operator/extend/logical_extend.h"
#include "planner/operator/logical_plan_util.h"
#include "planner/operator/scan/logical_scan_node_table.h"
#include "planner/planner.h"

using namespace kuzu::binder;
using namespace kuzu::common;

namespace kuzu {
namespace planner {

static std::vector<std::string> getAppliedPredicateVars(const SubqueryGraph& subqueryGraph,
    const expression_vector& predicates) {
    std::set<std::string> appliedVars;
    auto& queryGraph = subqueryGraph.queryGraph;
    for (auto& predicate : predicates) {
        auto collector = DependentVarNameCollector();
        collector.visit(predicate);
        auto variables = collector.getVarNames();
        if (!subqueryGraph.containAllVariables(variables)) {
            continue;
        }
        for (auto& variable : variables) {
            auto mapped = false;
            for (auto i = 0u; i < queryGraph.getNumQueryNodes(); i++) {
                auto node = queryGraph.getQueryNode(i);
                if (node->getUniqueName() == variable) {
                    appliedVars.insert(node->getVariableName());
                    mapped = true;
                    break;
                }
            }
            if (mapped) {
                continue;
            }
            for (auto i = 0u; i < queryGraph.getNumQueryRels(); i++) {
                auto rel = queryGraph.getQueryRel(i);
                if (rel->getUniqueName() == variable) {
                    appliedVars.insert(rel->getVariableName());
                    mapped = true;
                    break;
                }
            }
            if (!mapped) {
                throw RuntimeException("External cardinality supports predicates on query graph "
                                       "variables only. Unmapped variable: " +
                                       variable);
            }
        }
    }
    return {appliedVars.begin(), appliedVars.end()};
}

static nlohmann::json subqueryGraphToJson(const SubqueryGraph& subqueryGraph,
    const std::vector<std::string>& appliedPredicateVars = {}) {
    nlohmann::json nodes = nlohmann::json::array();
    auto& queryGraph = subqueryGraph.queryGraph;
    for (auto i = 0u; i < queryGraph.getNumQueryNodes(); i++) {
        if (!subqueryGraph.queryNodesSelector[i]) {
            continue;
        }
        auto node = queryGraph.getQueryNode(i);
        nodes.push_back({{"var", node->getVariableName()}});
    }
    nlohmann::json edges = nlohmann::json::array();
    for (auto i = 0u; i < queryGraph.getNumQueryRels(); i++) {
        if (!subqueryGraph.queryRelsSelector[i]) {
            continue;
        }
        auto rel = queryGraph.getQueryRel(i);
        edges.push_back({{"var", rel->getVariableName()},
            {"endpoint", rel->getSrcNode()->getVariableName() + "->" +
                             rel->getDstNode()->getVariableName()}});
    }
    return {{"nodes", std::move(nodes)}, {"edges", std::move(edges)},
        {"applied_predicate_vars", appliedPredicateVars}};
}

static nlohmann::json joinNodeIDsToJson(const expression_vector& joinNodeIDs) {
    nlohmann::json result = nlohmann::json::array();
    for (auto& joinNodeID : joinNodeIDs) {
        result.push_back(joinNodeID->getUniqueName());
    }
    return result;
}

void Planner::openDPPlanTrace() {
    if (dpPlanTraceLogDir.empty()) {
        return;
    }
    if (dpPlanTraceFile.is_open()) {
        dpPlanTraceFile.close();
    }
    dpPlanTraceEventSeq = 0;
    auto path =
        dpPlanTraceLogDir + "/dp_plan_trace_" + std::to_string(dpPlanTraceFileSeq++) + ".jsonl";
    dpPlanTraceFile.open(path);
}

void Planner::closeDPPlanTrace() {
    if (dpPlanTraceFile.is_open()) {
        dpPlanTraceFile.close();
    }
}

void Planner::addPlanToContext(const SubqueryGraph& subqueryGraph,
    std::unique_ptr<LogicalPlan> plan, const std::string& source) {
    auto appliedPredicateVars =
        getAppliedPredicateVars(subqueryGraph, context.getWhereExpressions());
    assignSubgraphCardinality(subqueryGraph, *plan);
    if (!dpPlanTraceFile.is_open()) {
        context.addPlan(subqueryGraph, std::move(plan));
        return;
    }
    nlohmann::json event;
    event["event_seq"] = dpPlanTraceEventSeq++;
    event["event"] = "add_plan";
    event["source"] = source;
    event["level"] = subqueryGraph.getTotalNumVariables();
    event["subgraph"] = subqueryGraphToJson(subqueryGraph, appliedPredicateVars);
    event["candidate_cost"] = plan->getCost();
    event["candidate_cardinality"] = plan->getCardinality();
    event["candidate_full_cardinality"] =
        JoinOrderUtil::getFullyFlatCardinality(plan->getLastOperatorRef());
    event["candidate_external_cardinality"] = plan->hasExternalCardinality() ?
                                                  nlohmann::json(plan->getExternalCardinality()) :
                                                  nlohmann::json(nullptr);
    event["candidate_join_encoding"] = LogicalPlanUtil::encodeJoin(*plan);
    auto result = context.addPlan(subqueryGraph, std::move(plan));
    event["decision"] = subplanAddDecisionToString(result.decision);
    event["plan_code"] = result.planCode;
    event["existing_cost"] = result.existingCost == UINT64_MAX ?
                                 nlohmann::json(nullptr) :
                                 nlohmann::json(result.existingCost);
    event["plan_count_before"] = result.planCountBefore;
    event["plan_count_after"] = result.planCountAfter;
    dpPlanTraceFile << event.dump() << "\n";
}

bool Planner::usesSubgraphCardinality() const {
    return cardHijacker != nullptr && cardHijacker->hasSubgraphCardinality();
}

static LogicalExtend* findUnaryExtend(LogicalOperator* op) {
    while (op != nullptr) {
        if (op->getOperatorType() == LogicalOperatorType::EXTEND) {
            return &op->cast<LogicalExtend>();
        }
        if (op->getNumChildren() != 1) {
            return nullptr;
        }
        op = op->getChild(0).get();
    }
    return nullptr;
}

static bool assignExtendedFactorizedCardinality(uint64_t fullCardinality, LogicalPlan& plan) {
    auto extend = findUnaryExtend(plan.getLastOperator().get());
    if (extend == nullptr) {
        return false;
    }
    auto nbrNodeID = extend->getNbrNode()->getInternalID();
    auto schema = plan.getSchema();
    if (!schema->isExpressionInScope(*nbrNodeID)) {
        return false;
    }
    auto nbrGroupPos = schema->getGroupPos(*nbrNodeID);
    if (schema->getGroup(nbrGroupPos)->isFlat()) {
        return false;
    }
    auto factorizedCardinality = std::max<uint64_t>(1, extend->getCardinality());
    long double otherMultiplier = 1.0;
    for (auto groupPos = 0u; groupPos < schema->getNumGroups(); ++groupPos) {
        auto group = schema->getGroup(groupPos);
        if (groupPos == nbrGroupPos || group->isFlat()) {
            continue;
        }
        auto multiplier = static_cast<long double>(group->getMultiplier());
        if (!std::isfinite(multiplier) || multiplier <= 0) {
            return false;
        }
        otherMultiplier *= multiplier;
        if (!std::isfinite(otherMultiplier)) {
            return false;
        }
    }
    auto targetFullCardinality = std::max<uint64_t>(1, fullCardinality);
    auto residualMultiplier = static_cast<long double>(targetFullCardinality) /
                              (static_cast<long double>(factorizedCardinality) * otherMultiplier);
    auto residualMultiplierDouble = static_cast<double>(residualMultiplier);
    if (!std::isfinite(residualMultiplierDouble) || residualMultiplierDouble <= 0) {
        return false;
    }
    schema->getGroup(nbrGroupPos)->setMultiplier(residualMultiplierDouble);
    plan.getLastOperator()->setCardinality(factorizedCardinality);
    return true;
}

void Planner::assignSubgraphCardinality(const SubqueryGraph& subqueryGraph,
    LogicalPlan& plan) const {
    if (!usesSubgraphCardinality()) {
        return;
    }
    auto appliedPredicateVars =
        getAppliedPredicateVars(subqueryGraph, context.getWhereExpressions());
    auto cardinality = cardHijacker->lookupSubgraphCardinality(subqueryGraph, appliedPredicateVars);
    if (cardinality.has_value()) {
        auto assignedAsExtend = plan.hasExternalCardinality() &&
                                assignExtendedFactorizedCardinality(cardinality.value(), plan);
        if (!assignedAsExtend) {
            plan.getLastOperator()->setCardinality(JoinOrderUtil::getFactorizedCardinality(
                cardinality.value(), plan.getLastOperatorRef()));
        }
        plan.setExternalCardinality(cardinality.value());
    } else {
        throw RuntimeException("Missing full cardinality for subgraph: " +
                               subqueryGraphToJson(subqueryGraph, appliedPredicateVars).dump());
    }
}

void Planner::validateSubgraphCardinalityScope(const QueryGraph& queryGraph,
    const QueryGraphPlanningInfo& info) const {
    if (!usesSubgraphCardinality()) {
        return;
    }
    if (info.subqueryType != SubqueryPlanningType::NONE || info.hint != nullptr) {
        throw RuntimeException("KUZU_SUBGRAPH_CARDINALITY_FILE supports only uncorrelated MATCH "
                               "queries without join hints.");
    }
    for (auto& rel : queryGraph.getQueryRels()) {
        if (rel->getRelType() != QueryRelType::NON_RECURSIVE) {
            throw RuntimeException("KUZU_SUBGRAPH_CARDINALITY_FILE does not support recursive "
                                   "relationship patterns.");
        }
    }
}

void Planner::recordDPPlanCostPruned(const SubqueryGraph& subqueryGraph, const std::string& source,
    uint64_t candidateCost, uint64_t maxCost, const LogicalPlan& probePlan,
    const LogicalPlan& buildPlan, const expression_vector& joinNodeIDs) {
    if (!dpPlanTraceFile.is_open()) {
        return;
    }
    nlohmann::json event;
    event["event_seq"] = dpPlanTraceEventSeq++;
    event["event"] = "cost_pruned";
    event["source"] = source;
    event["decision"] = "rejected_max_cost";
    event["level"] = subqueryGraph.getTotalNumVariables();
    event["subgraph"] = subqueryGraphToJson(subqueryGraph,
        getAppliedPredicateVars(subqueryGraph, context.getWhereExpressions()));
    event["candidate_cost"] = candidateCost;
    event["max_cost"] = maxCost;
    event["join_node_ids"] = joinNodeIDsToJson(joinNodeIDs);
    event["probe_cost"] = probePlan.getCost();
    event["probe_cardinality"] = probePlan.getCardinality();
    event["probe_full_cardinality"] =
        JoinOrderUtil::getFullyFlatCardinality(probePlan.getLastOperatorRef());
    event["probe_external_cardinality"] = probePlan.hasExternalCardinality() ?
                                              nlohmann::json(probePlan.getExternalCardinality()) :
                                              nlohmann::json(nullptr);
    event["probe_join_encoding"] = LogicalPlanUtil::encodeJoin(const_cast<LogicalPlan&>(probePlan));
    event["build_cost"] = buildPlan.getCost();
    event["build_cardinality"] = buildPlan.getCardinality();
    event["build_full_cardinality"] =
        JoinOrderUtil::getFullyFlatCardinality(buildPlan.getLastOperatorRef());
    event["build_external_cardinality"] = buildPlan.hasExternalCardinality() ?
                                              nlohmann::json(buildPlan.getExternalCardinality()) :
                                              nlohmann::json(nullptr);
    event["build_join_encoding"] = LogicalPlanUtil::encodeJoin(const_cast<LogicalPlan&>(buildPlan));
    dpPlanTraceFile << event.dump() << "\n";
}

std::unique_ptr<LogicalPlan> Planner::planQueryGraphCollection(
    const QueryGraphCollection& queryGraphCollection, const QueryGraphPlanningInfo& info) {
    return getBestPlan(enumerateQueryGraphCollection(queryGraphCollection, info));
}

std::unique_ptr<LogicalPlan> Planner::planQueryGraphCollectionInNewContext(
    const QueryGraphCollection& queryGraphCollection, const QueryGraphPlanningInfo& info) {
    auto prevContext = enterNewContext();
    auto plans = enumerateQueryGraphCollection(queryGraphCollection, info);
    exitContext(std::move(prevContext));
    return getBestPlan(std::move(plans));
}

static int32_t getConnectedQueryGraphIdx(const QueryGraphCollection& queryGraphCollection,
    const QueryGraphPlanningInfo& info) {
    for (auto i = 0u; i < queryGraphCollection.getNumQueryGraphs(); ++i) {
        auto queryGraph = queryGraphCollection.getQueryGraph(i);
        for (auto& queryNode : queryGraph->getQueryNodes()) {
            if (info.containsCorrExpr(*queryNode->getInternalID())) {
                return i;
            }
        }
    }
    return -1;
}

std::vector<std::unique_ptr<LogicalPlan>> Planner::enumerateQueryGraphCollection(
    const QueryGraphCollection& queryGraphCollection, const QueryGraphPlanningInfo& info) {
    KU_ASSERT(queryGraphCollection.getNumQueryGraphs() > 0);
    if (usesSubgraphCardinality() && queryGraphCollection.getNumQueryGraphs() != 1) {
        throw RuntimeException(
            "KUZU_SUBGRAPH_CARDINALITY_FILE requires one connected query graph.");
    }
    auto& corrExprs = info.corrExprs;
    int32_t queryGraphIdxToPlanExpressionsScan = -1;
    if (info.subqueryType == SubqueryPlanningType::CORRELATED) {
        // Pick a query graph to plan ExpressionsScan. If -1 is returned, we fall back to cross
        // product.
        queryGraphIdxToPlanExpressionsScan = getConnectedQueryGraphIdx(queryGraphCollection, info);
    }
    std::unordered_set<uint32_t> evaluatedPredicatesIndices;
    std::vector<std::vector<std::unique_ptr<LogicalPlan>>> plansPerQueryGraph;
    for (auto i = 0u; i < queryGraphCollection.getNumQueryGraphs(); ++i) {
        auto queryGraph = queryGraphCollection.getQueryGraph(i);
        // Extract predicates for current query graph
        std::unordered_set<uint32_t> predicateToEvaluateIndices;
        for (auto j = 0u; j < info.predicates.size(); ++j) {
            if (info.predicates[j]->expressionType == ExpressionType::LITERAL) {
                continue;
            }
            if (evaluatedPredicatesIndices.contains(j)) {
                continue;
            }
            if (queryGraph->canProjectExpression(info.predicates[j])) {
                predicateToEvaluateIndices.insert(j);
            }
        }
        evaluatedPredicatesIndices.insert(predicateToEvaluateIndices.begin(),
            predicateToEvaluateIndices.end());
        expression_vector predicatesToEvaluate;
        for (auto idx : predicateToEvaluateIndices) {
            predicatesToEvaluate.push_back(info.predicates[idx]);
        }
        std::vector<std::unique_ptr<LogicalPlan>> plans;
        auto newInfo = info;
        newInfo.predicates = predicatesToEvaluate;
        switch (info.subqueryType) {
        case SubqueryPlanningType::NONE:
        case SubqueryPlanningType::UNNEST_CORRELATED: {
            plans = enumerateQueryGraph(*queryGraph, newInfo);
        } break;
        case SubqueryPlanningType::CORRELATED: {
            if (i == (uint32_t)queryGraphIdxToPlanExpressionsScan) {
                // Plan ExpressionsScan with current query graph.
                plans = enumerateQueryGraph(*queryGraph, newInfo);
            } else {
                // Plan current query graph as an isolated query graph.
                newInfo.subqueryType = SubqueryPlanningType::NONE;
                plans = enumerateQueryGraph(*queryGraph, newInfo);
            }
        } break;
        default:
            KU_UNREACHABLE;
        }
        plansPerQueryGraph.push_back(std::move(plans));
    }
    // Fail to plan ExpressionsScan with any query graph. Plan it independently and fall back to
    // cross product.
    if (info.subqueryType == SubqueryPlanningType::CORRELATED &&
        queryGraphIdxToPlanExpressionsScan == -1) {
        auto plan = std::make_unique<LogicalPlan>();
        appendExpressionsScan(corrExprs, *plan);
        appendDistinct(corrExprs, *plan);
        std::vector<std::unique_ptr<LogicalPlan>> plans;
        plans.push_back(std::move(plan));
        plansPerQueryGraph.push_back(std::move(plans));
    }
    // Take cross products
    auto result = std::move(plansPerQueryGraph[0]);
    for (auto i = 1u; i < plansPerQueryGraph.size(); ++i) {
        result = planCrossProduct(std::move(result), std::move(plansPerQueryGraph[i]));
    }
    // Apply remaining predicates
    expression_vector remainingPredicates;
    for (auto i = 0u; i < info.predicates.size(); ++i) {
        if (!evaluatedPredicatesIndices.contains(i)) {
            remainingPredicates.push_back(info.predicates[i]);
        }
    }
    for (auto& plan : result) {
        for (auto& predicate : remainingPredicates) {
            appendFilter(predicate, *plan);
        }
    }
    return result;
}

std::vector<std::unique_ptr<LogicalPlan>> Planner::enumerateQueryGraph(const QueryGraph& queryGraph,
    const QueryGraphPlanningInfo& info) {
    validateSubgraphCardinalityScope(queryGraph, info);
    context.init(&queryGraph, info.predicates);
    cardinalityEstimator.initNodeIDDom(clientContext->getTransaction(), queryGraph);
    if (info.hint != nullptr) {
        auto constructor =
            JoinTreeConstructor(queryGraph, propertyExprCollection, info.predicates, info);
        auto joinTree = constructor.construct(info.hint);
        auto plan = JoinPlanSolver(this).solve(joinTree);
        std::vector<std::unique_ptr<LogicalPlan>> result;
        result.push_back(plan.shallowCopy());
        cardinalityEstimator.clearPerQueryGraphStats();
        return result;
    }
    openDPPlanTrace();
    planBaseTableScans(info);
    applyCardinalityOverrides(context.currentLevel); // level 1: base node scans
    context.currentLevel++;
    while (context.currentLevel < context.maxLevel) {
        planLevel(context.currentLevel);
        applyCardinalityOverrides(context.currentLevel);
        context.currentLevel++;
    }
    collectCardinalityTrace(); // read cardinalities before the final plans are moved out
    auto plans = std::move(context.getPlans(context.getFullyMatchedSubqueryGraph()));
    dumpPlanCandidates(plans, "query_graph");
    if (queryGraph.isEmpty()) {
        for (auto& plan : plans) {
            appendEmptyResult(*plan);
        }
    }
    closeDPPlanTrace();
    cardinalityEstimator.clearPerQueryGraphStats();
    return plans;
}

void Planner::applyCardinalityOverrides(uint32_t level) {
    if (cardHijacker == nullptr || !cardHijacker->hasOverride()) {
        return;
    }
    for (auto& subgraph : context.subPlansTable->getSubqueryGraphs(level)) {
        auto card = cardHijacker->lookupOverride(subgraph);
        if (!card.has_value()) {
            continue;
        }
        // Force the external cardinality onto every candidate plan of this subgraph so that
        // it flows into the cost model of the larger subgraphs that consume it.
        for (auto& plan : context.getPlans(subgraph)) {
            plan->getLastOperator()->setCardinality(card.value());
        }
    }
}

void Planner::collectCardinalityTrace() {
    if (cardHijacker == nullptr || !cardHijacker->hasTrace()) {
        return;
    }
    for (auto level = 1u; level < context.maxLevel; level++) {
        for (auto& subgraph : context.subPlansTable->getSubqueryGraphs(level)) {
            auto& plans = context.getPlans(subgraph);
            if (plans.empty()) {
                continue;
            }
            auto minCard = std::numeric_limits<cardinality_t>::max();
            cardinality_t maxCard = 0;
            auto minFullCard = std::numeric_limits<cardinality_t>::max();
            cardinality_t maxFullCard = 0;
            auto bestCost = std::numeric_limits<uint64_t>::max();
            cardinality_t chosenCard = plans.front()->getCardinality();
            cardinality_t chosenFullCard =
                JoinOrderUtil::getFullyFlatCardinality(plans.front()->getLastOperatorRef());
            for (auto& plan : plans) {
                auto card = plan->getCardinality();
                auto fullCard = JoinOrderUtil::getFullyFlatCardinality(plan->getLastOperatorRef());
                minCard = std::min(minCard, card);
                maxCard = std::max(maxCard, card);
                minFullCard = std::min(minFullCard, fullCard);
                maxFullCard = std::max(maxFullCard, fullCard);
                if (plan->getCost() < bestCost) {
                    bestCost = plan->getCost();
                    chosenCard = card;
                    chosenFullCard = fullCard;
                }
            }
            cardHijacker->recordSubgraph(subgraph, level,
                getAppliedPredicateVars(subgraph, context.getWhereExpressions()), chosenCard,
                minCard, maxCard, chosenFullCard, minFullCard, maxFullCard,
                static_cast<uint32_t>(plans.size()));
        }
    }
    cardHijacker->flushTrace();
}

void Planner::planLevel(uint32_t level) {
    KU_ASSERT(level > 1);
    if (level > MAX_LEVEL_TO_PLAN_EXACTLY) {
        planLevelApproximately(level);
    } else {
        planLevelExactly(level);
    }
}

void Planner::planLevelExactly(uint32_t level) {
    auto maxLeftLevel = floor(level / 2.0);
    for (auto leftLevel = 1u; leftLevel <= maxLeftLevel; ++leftLevel) {
        auto rightLevel = level - leftLevel;
        if (leftLevel > 1) { // wcoj requires at least 2 rels
            planWCOJoin(leftLevel, rightLevel);
        }
        planInnerJoin(leftLevel, rightLevel);
    }
}

void Planner::planLevelApproximately(uint32_t level) {
    planInnerJoin(1, level - 1);
}

void Planner::planBaseTableScans(const QueryGraphPlanningInfo& info) {
    auto queryGraph = context.getQueryGraph();
    switch (info.subqueryType) {
    case SubqueryPlanningType::NONE: {
        for (auto nodePos = 0u; nodePos < queryGraph->getNumQueryNodes(); ++nodePos) {
            planNodeScan(nodePos);
        }
    } break;
    case SubqueryPlanningType::UNNEST_CORRELATED: {
        for (auto nodePos = 0u; nodePos < queryGraph->getNumQueryNodes(); ++nodePos) {
            auto queryNode = queryGraph->getQueryNode(nodePos);
            if (info.containsCorrExpr(*queryNode->getInternalID())) {
                // In un-nested subquery, e.g. MATCH (a) OPTIONAL MATCH (a)-[e1]->(b), the inner
                // query ("(a)-[e1]->(b)") needs to scan a, which is already scanned in the outer
                // query (a). To avoid scanning storage twice, we keep track of node table "a" and
                // make sure when planning inner query, we only scan internal ID of "a".
                planNodeIDScan(nodePos, info);
            } else {
                planNodeScan(nodePos);
            }
        }
    } break;
    case SubqueryPlanningType::CORRELATED: {
        for (auto nodePos = 0u; nodePos < queryGraph->getNumQueryNodes(); ++nodePos) {
            auto queryNode = queryGraph->getQueryNode(nodePos);
            if (info.containsCorrExpr(*queryNode->getInternalID())) {
                continue;
            }
            planNodeScan(nodePos);
        }
        planCorrelatedExpressionsScan(info);
    } break;
    default:
        KU_UNREACHABLE;
    }
    for (auto relPos = 0u; relPos < queryGraph->getNumQueryRels(); ++relPos) {
        planRelScan(relPos);
    }
}

void Planner::planCorrelatedExpressionsScan(const QueryGraphPlanningInfo& info) {
    auto queryGraph = context.getQueryGraph();
    auto newSubgraph = context.getEmptySubqueryGraph();
    auto& corrExprs = info.corrExprs;
    for (auto nodePos = 0u; nodePos < queryGraph->getNumQueryNodes(); ++nodePos) {
        auto queryNode = queryGraph->getQueryNode(nodePos);
        if (info.containsCorrExpr(*queryNode->getInternalID())) {
            newSubgraph.addQueryNode(nodePos);
        }
    }
    auto plan = std::make_unique<LogicalPlan>();
    appendExpressionsScan(corrExprs, *plan);
    plan->getLastOperator()->setCardinality(info.corrExprsCard);
    auto predicates = getNewlyMatchedExprs(context.getEmptySubqueryGraph(), newSubgraph,
        context.getWhereExpressions());
    appendFilters(predicates, *plan);
    appendDistinct(corrExprs, *plan);
    addPlanToContext(newSubgraph, std::move(plan), "correlated_expressions_scan");
}

void Planner::planNodeScan(uint32_t nodePos) {
    auto node = context.queryGraph->getQueryNode(nodePos);
    auto newSubgraph = context.getEmptySubqueryGraph();
    newSubgraph.addQueryNode(nodePos);
    auto plan = std::make_unique<LogicalPlan>();
    auto properties = getProperties(*node);
    appendScanNodeTable(node->getInternalID(), node->getTableIDs(), properties, *plan);
    auto predicates = getNewlyMatchedExprs(context.getEmptySubqueryGraph(), newSubgraph,
        context.getWhereExpressions());
    appendFilters(predicates, *plan);
    addPlanToContext(newSubgraph, std::move(plan), "node_scan");
}

void Planner::planNodeIDScan(uint32_t nodePos, const QueryGraphPlanningInfo& info) {
    auto node = context.queryGraph->getQueryNode(nodePos);
    auto newSubgraph = context.getEmptySubqueryGraph();
    newSubgraph.addQueryNode(nodePos);
    auto plan = std::make_unique<LogicalPlan>();

    // NodeID will be a join condition with outer plan so very likely we will apply a semi mask
    // later in the optimization stage. So we can assume the cardinality will not exceed outer
    // plan cardinality.
    cardinalityEstimator.addPerQueryGraphNodeIDDom(*node->getInternalID(), info.corrExprsCard);

    appendScanNodeTable(node->getInternalID(), node->getTableIDs(), {}, *plan);
    addPlanToContext(newSubgraph, std::move(plan), "node_id_scan");
}

static std::pair<std::shared_ptr<NodeExpression>, std::shared_ptr<NodeExpression>>
getBoundAndNbrNodes(const RelExpression& rel, ExtendDirection direction) {
    KU_ASSERT(direction != ExtendDirection::BOTH);
    auto boundNode = direction == ExtendDirection::FWD ? rel.getSrcNode() : rel.getDstNode();
    auto dstNode = direction == ExtendDirection::FWD ? rel.getDstNode() : rel.getSrcNode();
    return make_pair(boundNode, dstNode);
}

static ExtendDirection getExtendDirection(const binder::RelExpression& relExpression,
    const binder::NodeExpression& boundNode) {
    if (relExpression.getDirectionType() == binder::RelDirectionType::BOTH) {
        KU_ASSERT(relExpression.getExtendDirections().size() == common::NUM_REL_DIRECTIONS);
        return ExtendDirection::BOTH;
    }
    if (relExpression.getSrcNodeName() == boundNode.getUniqueName()) {
        return ExtendDirection::FWD;
    } else {
        return ExtendDirection::BWD;
    }
}

void Planner::planRelScan(uint32_t relPos) {
    const auto rel = context.queryGraph->getQueryRel(relPos);
    auto newSubgraph = context.getEmptySubqueryGraph();
    newSubgraph.addQueryRel(relPos);
    const auto predicates = getNewlyMatchedExprs(context.getEmptySubqueryGraph(), newSubgraph,
        context.getWhereExpressions());
    for (const auto direction : rel->getExtendDirections()) {
        auto plan = std::make_unique<LogicalPlan>();
        auto [boundNode, nbrNode] = getBoundAndNbrNodes(*rel, direction);
        const auto extendDirection = getExtendDirection(*rel, *boundNode);
        appendScanNodeTable(boundNode->getInternalID(), boundNode->getTableIDs(), {}, *plan);
        appendExtend(boundNode, nbrNode, rel, extendDirection, getProperties(*rel), *plan);
        appendFilters(predicates, *plan);
        addPlanToContext(newSubgraph, std::move(plan), "rel_scan");
    }
}

void Planner::appendExtend(std::shared_ptr<NodeExpression> boundNode,
    std::shared_ptr<NodeExpression> nbrNode, std::shared_ptr<RelExpression> rel,
    ExtendDirection direction, const binder::expression_vector& properties, LogicalPlan& plan) {
    switch (rel->getRelType()) {
    case QueryRelType::NON_RECURSIVE: {
        auto extendFromSource = *boundNode == *rel->getSrcNode();
        appendNonRecursiveExtend(boundNode, nbrNode, rel, direction, extendFromSource, properties,
            plan);
    } break;
    case QueryRelType::VARIABLE_LENGTH_WALK:
    case QueryRelType::VARIABLE_LENGTH_TRAIL:
    case QueryRelType::VARIABLE_LENGTH_ACYCLIC:
    case QueryRelType::SHORTEST:
    case QueryRelType::ALL_SHORTEST:
    case QueryRelType::WEIGHTED_SHORTEST:
    case QueryRelType::ALL_WEIGHTED_SHORTEST: {
        appendRecursiveExtend(boundNode, nbrNode, rel, direction, plan);
    } break;
    default:
        KU_UNREACHABLE;
    }
}

static std::unordered_map<uint32_t, std::vector<std::shared_ptr<RelExpression>>>
populateIntersectRelCandidates(const QueryGraph& queryGraph, const SubqueryGraph& subgraph) {
    std::unordered_map<uint32_t, std::vector<std::shared_ptr<RelExpression>>>
        intersectNodePosToRelsMap;
    for (auto relPos : subgraph.getRelNbrPositions()) {
        auto rel = queryGraph.getQueryRel(relPos);
        if (!queryGraph.containsQueryNode(rel->getSrcNodeName()) ||
            !queryGraph.containsQueryNode(rel->getDstNodeName())) {
            continue;
        }
        auto srcNodePos = queryGraph.getQueryNodeIdx(rel->getSrcNodeName());
        auto dstNodePos = queryGraph.getQueryNodeIdx(rel->getDstNodeName());
        auto isSrcConnected = subgraph.queryNodesSelector[srcNodePos];
        auto isDstConnected = subgraph.queryNodesSelector[dstNodePos];
        // Closing rel should be handled with inner join.
        if (isSrcConnected && isDstConnected) {
            continue;
        }
        auto intersectNodePos = isSrcConnected ? dstNodePos : srcNodePos;
        if (!intersectNodePosToRelsMap.contains(intersectNodePos)) {
            intersectNodePosToRelsMap.insert(
                {intersectNodePos, std::vector<std::shared_ptr<RelExpression>>{}});
        }
        intersectNodePosToRelsMap.at(intersectNodePos).push_back(rel);
    }
    return intersectNodePosToRelsMap;
}

void Planner::planWCOJoin(uint32_t leftLevel, uint32_t rightLevel) {
    KU_ASSERT(leftLevel <= rightLevel);
    auto queryGraph = context.getQueryGraph();
    for (auto& rightSubgraph : context.subPlansTable->getSubqueryGraphs(rightLevel)) {
        auto candidates = populateIntersectRelCandidates(*queryGraph, rightSubgraph);
        for (auto& [intersectNodePos, rels] : candidates) {
            if (rels.size() == leftLevel) {
                auto intersectNode = queryGraph->getQueryNode(intersectNodePos);
                planWCOJoin(rightSubgraph, rels, intersectNode);
            }
        }
    }
}

static LogicalOperator* getSequentialScan(LogicalOperator* op) {
    switch (op->getOperatorType()) {
    case LogicalOperatorType::FLATTEN:
    case LogicalOperatorType::FILTER:
    case LogicalOperatorType::EXTEND:
    case LogicalOperatorType::PROJECTION: { // operators we directly search through
        return getSequentialScan(op->getChild(0).get());
    }
    case LogicalOperatorType::SCAN_NODE_TABLE: {
        return op;
    }
    default:
        return nullptr;
    }
}

// Check whether given node ID has sequential guarantee on the plan.
static bool isNodeSequentialOnPlan(const LogicalPlan& plan, const NodeExpression& node) {
    const auto seqScan = getSequentialScan(plan.getLastOperator().get());
    if (seqScan == nullptr) {
        return false;
    }
    const auto sequentialScan = ku_dynamic_cast<LogicalScanNodeTable*>(seqScan);
    return sequentialScan->getNodeID()->getUniqueName() == node.getInternalID()->getUniqueName();
}

// As a heuristic for wcoj, we always pick rel scan that starts from the bound node.
static std::unique_ptr<LogicalPlan> getWCOJBuildPlanForRel(
    std::vector<std::unique_ptr<LogicalPlan>>& candidatePlans, const NodeExpression& boundNode) {
    std::unique_ptr<LogicalPlan> result;
    for (auto& candidatePlan : candidatePlans) {
        if (isNodeSequentialOnPlan(*candidatePlan, boundNode)) {
            KU_ASSERT(result == nullptr);
            result = candidatePlan->shallowCopy();
        }
    }
    return result;
}

void Planner::planWCOJoin(const SubqueryGraph& subgraph,
    const std::vector<std::shared_ptr<RelExpression>>& rels,
    const std::shared_ptr<NodeExpression>& intersectNode) {
    auto newSubgraph = subgraph;
    std::vector<SubqueryGraph> prevSubgraphs;
    prevSubgraphs.push_back(subgraph);
    expression_vector boundNodeIDs;
    std::vector<std::unique_ptr<LogicalPlan>> relPlans;
    for (auto& rel : rels) {
        auto boundNode = rel->getSrcNodeName() == intersectNode->getUniqueName() ?
                             rel->getDstNode() :
                             rel->getSrcNode();

        // stop if the rel pattern's supported rel directions don't contain the current direction
        const auto extendDirection = getExtendDirection(*rel, *boundNode);
        if (extendDirection != common::ExtendDirection::BOTH &&
            !common::containsValue(rel->getExtendDirections(), extendDirection)) {
            return;
        }

        boundNodeIDs.push_back(boundNode->getInternalID());
        auto relPos = context.getQueryGraph()->getQueryRelIdx(rel->getUniqueName());
        auto prevSubgraph = context.getEmptySubqueryGraph();
        prevSubgraph.addQueryRel(relPos);
        prevSubgraphs.push_back(subgraph);
        newSubgraph.addQueryRel(relPos);
        // fetch build plans for rel
        auto relSubgraph = context.getEmptySubqueryGraph();
        relSubgraph.addQueryRel(relPos);
        KU_ASSERT(context.subPlansTable->containSubgraphPlans(relSubgraph));
        auto& relPlanCandidates = context.subPlansTable->getSubgraphPlans(relSubgraph);
        auto relPlan = getWCOJBuildPlanForRel(relPlanCandidates, *boundNode);
        if (relPlan == nullptr) { // Cannot find a suitable rel plan.
            return;
        }
        relPlans.push_back(std::move(relPlan));
    }
    auto predicates =
        getNewlyMatchedExprs(prevSubgraphs, newSubgraph, context.getWhereExpressions());
    for (auto& leftPlan : context.getPlans(subgraph)) {
        // Disable WCOJ if intersect node is in the scope of probe plan. This happens in the case
        // like, MATCH (a)-[e1]->(b), (b)-[e2]->(a), (a)-[e3]->(b).
        // When we perform edge-at-a-time enumeration, at some point we will in the state of e1 as
        // probe side and e2, e3 as build side and we attempt to apply WCOJ. However, the right
        // approach is to build e1, e2, e3 and intersect on a common node (either a or b).
        // I tend to disable WCOJ for this case for now. The proper fix should be move to
        // node-at-a-time enumeration and re-enable WCOJ.
        // TODO(Xiyang): Fixme according to the description above.
        if (leftPlan->getSchema()->isExpressionInScope(*intersectNode->getInternalID())) {
            continue;
        }
        auto leftPlanCopy = leftPlan->shallowCopy();
        std::vector<std::unique_ptr<LogicalPlan>> rightPlansCopy;
        rightPlansCopy.reserve(relPlans.size());
        for (auto& relPlan : relPlans) {
            rightPlansCopy.push_back(relPlan->shallowCopy());
        }
        appendIntersect(intersectNode->getInternalID(), boundNodeIDs, *leftPlanCopy,
            rightPlansCopy);
        for (auto& predicate : predicates) {
            appendFilter(predicate, *leftPlanCopy);
        }
        addPlanToContext(newSubgraph, std::move(leftPlanCopy), "wcoj_intersect");
    }
}

// E.g. Query graph (a)-[e1]->(b), (b)-[e2]->(a) and join between (a)-[e1] and [e2]
// Since (b) is not in the scope of any join subgraph, join node is analyzed as (a) only, However,
// [e1] and [e2] are also connected at (b) implicitly. So actual join nodes should be (a) and (b).
// We prune such join.
// Note that this does not mean we may lose good plan. An equivalent join can be found between [e2]
// and (a)-[e1]->(b).
static bool needPruneImplicitJoins(const SubqueryGraph& leftSubgraph,
    const SubqueryGraph& rightSubgraph, uint32_t numJoinNodes) {
    auto leftNodePositions = leftSubgraph.getNodePositionsIgnoringNodeSelector();
    auto rightNodePositions = rightSubgraph.getNodePositionsIgnoringNodeSelector();
    auto intersectionSize = 0u;
    for (auto& pos : leftNodePositions) {
        if (rightNodePositions.contains(pos)) {
            intersectionSize++;
        }
    }
    return intersectionSize != numJoinNodes;
}

void Planner::planInnerJoin(uint32_t leftLevel, uint32_t rightLevel) {
    KU_ASSERT(leftLevel <= rightLevel);
    for (auto& rightSubgraph : context.subPlansTable->getSubqueryGraphs(rightLevel)) {
        for (auto& nbrSubgraph : rightSubgraph.getNbrSubgraphs(leftLevel)) {
            // E.g. MATCH (a)->(b) MATCH (b)->(c)
            // Since we merge query graph for multipart query, during enumeration for the second
            // match, the query graph is (a)->(b)->(c). However, we omit plans corresponding to the
            // first match (i.e. (a)->(b)).
            if (!context.containPlans(nbrSubgraph)) {
                continue;
            }
            auto joinNodePositions = rightSubgraph.getConnectedNodePos(nbrSubgraph);
            auto joinNodes = context.queryGraph->getQueryNodes(joinNodePositions);
            if (needPruneImplicitJoins(nbrSubgraph, rightSubgraph, joinNodes.size())) {
                continue;
            }
            // If index nested loop (INL) join is possible, we prune hash join plans
            if (tryPlanINLJoin(rightSubgraph, nbrSubgraph, joinNodes)) {
                continue;
            }
            planInnerHashJoin(rightSubgraph, nbrSubgraph, joinNodes, leftLevel != rightLevel);
        }
    }
}

bool Planner::tryPlanINLJoin(const SubqueryGraph& subgraph, const SubqueryGraph& otherSubgraph,
    const std::vector<std::shared_ptr<NodeExpression>>& joinNodes) {
    if (joinNodes.size() > 1) {
        return false;
    }
    if (!subgraph.isSingleRel() && !otherSubgraph.isSingleRel()) {
        return false;
    }
    if (subgraph.isSingleRel()) { // Always put single rel subgraph to right.
        return tryPlanINLJoin(otherSubgraph, subgraph, joinNodes);
    }
    auto relPos = UINT32_MAX;
    for (auto i = 0u; i < context.queryGraph->getNumQueryRels(); ++i) {
        if (otherSubgraph.queryRelsSelector[i]) {
            relPos = i;
        }
    }
    KU_ASSERT(relPos != UINT32_MAX);
    auto rel = context.queryGraph->getQueryRel(relPos);
    const auto& boundNode = joinNodes[0];
    auto nbrNode =
        boundNode->getUniqueName() == rel->getSrcNodeName() ? rel->getDstNode() : rel->getSrcNode();
    auto extendDirection = getExtendDirection(*rel, *boundNode);
    if (extendDirection != common::ExtendDirection::BOTH &&
        !common::containsValue(rel->getExtendDirections(), extendDirection)) {
        return false;
    }
    auto newSubgraph = subgraph;
    newSubgraph.addQueryRel(relPos);
    auto predicates = getNewlyMatchedExprs(subgraph, newSubgraph, context.getWhereExpressions());
    bool hasAppliedINLJoin = false;
    for (auto& prevPlan : context.getPlans(subgraph)) {
        if (isNodeSequentialOnPlan(*prevPlan, *boundNode)) {
            auto plan = prevPlan->shallowCopy();
            appendExtend(boundNode, nbrNode, rel, extendDirection, getProperties(*rel), *plan);
            appendFilters(predicates, *plan);
            addPlanToContext(newSubgraph, std::move(plan), "inl_extend");
            hasAppliedINLJoin = true;
        }
    }
    return hasAppliedINLJoin;
}

void Planner::planInnerHashJoin(const SubqueryGraph& subgraph, const SubqueryGraph& otherSubgraph,
    const std::vector<std::shared_ptr<NodeExpression>>& joinNodes, bool flipPlan) {
    auto newSubgraph = subgraph;
    newSubgraph.addSubqueryGraph(otherSubgraph);
    auto maxCost = context.subPlansTable->getMaxCost(newSubgraph);
    expression_vector joinNodeIDs;
    for (auto& joinNode : joinNodes) {
        joinNodeIDs.push_back(joinNode->getInternalID());
    }
    auto predicates =
        getNewlyMatchedExprs(subgraph, otherSubgraph, newSubgraph, context.getWhereExpressions());
    for (auto& leftPlan : context.getPlans(subgraph)) {
        for (auto& rightPlan : context.getPlans(otherSubgraph)) {
            auto hashJoinCost = CostModel::computeHashJoinCost(joinNodeIDs, *leftPlan, *rightPlan);
            if (hashJoinCost < maxCost || disableHashJoinMaxCostPrune) {
                auto leftPlanProbeCopy = leftPlan->shallowCopy();
                auto rightPlanBuildCopy = rightPlan->shallowCopy();
                appendHashJoin(joinNodeIDs, JoinType::INNER, *leftPlanProbeCopy,
                    *rightPlanBuildCopy, *leftPlanProbeCopy);
                appendFilters(predicates, *leftPlanProbeCopy);
                auto source = hashJoinCost < maxCost ? "hash_join" : "hash_join_maxcost_bypassed";
                addPlanToContext(newSubgraph, std::move(leftPlanProbeCopy), source);
            } else {
                recordDPPlanCostPruned(newSubgraph, "hash_join", hashJoinCost, maxCost, *leftPlan,
                    *rightPlan, joinNodeIDs);
            }
            // flip build and probe side to get another HashJoin plan
            if (!flipPlan) {
                continue;
            }
            auto flippedHashJoinCost =
                CostModel::computeHashJoinCost(joinNodeIDs, *rightPlan, *leftPlan);
            if (flippedHashJoinCost < maxCost || disableHashJoinMaxCostPrune) {
                auto leftPlanBuildCopy = leftPlan->shallowCopy();
                auto rightPlanProbeCopy = rightPlan->shallowCopy();
                appendHashJoin(joinNodeIDs, JoinType::INNER, *rightPlanProbeCopy,
                    *leftPlanBuildCopy, *rightPlanProbeCopy);
                appendFilters(predicates, *rightPlanProbeCopy);
                auto source = flippedHashJoinCost < maxCost ? "hash_join_flipped" :
                                                              "hash_join_flipped_maxcost_bypassed";
                addPlanToContext(newSubgraph, std::move(rightPlanProbeCopy), source);
            } else {
                recordDPPlanCostPruned(newSubgraph, "hash_join_flipped", flippedHashJoinCost,
                    maxCost, *rightPlan, *leftPlan, joinNodeIDs);
            }
        }
    }
}

std::vector<std::unique_ptr<LogicalPlan>> Planner::planCrossProduct(
    std::vector<std::unique_ptr<LogicalPlan>> leftPlans,
    std::vector<std::unique_ptr<LogicalPlan>> rightPlans) {
    std::vector<std::unique_ptr<LogicalPlan>> result;
    for (auto& leftPlan : leftPlans) {
        for (auto& rightPlan : rightPlans) {
            auto leftPlanCopy = leftPlan->shallowCopy();
            auto rightPlanCopy = rightPlan->shallowCopy();
            appendCrossProduct(*leftPlanCopy, *rightPlanCopy, *leftPlanCopy);
            result.push_back(std::move(leftPlanCopy));
        }
    }
    return result;
}

static bool isExpressionNewlyMatched(const std::vector<SubqueryGraph>& prevs,
    const SubqueryGraph& newSubgraph, const std::shared_ptr<Expression>& expression) {
    auto collector = DependentVarNameCollector();
    collector.visit(expression);
    auto variables = collector.getVarNames();
    for (auto& prev : prevs) {
        if (prev.containAllVariables(variables)) {
            return false; // matched in prev subgraph
        }
    }
    return newSubgraph.containAllVariables(variables);
}

expression_vector Planner::getNewlyMatchedExprs(const std::vector<SubqueryGraph>& prevs,
    const SubqueryGraph& new_, const expression_vector& exprs) {
    expression_vector result;
    for (auto& expr : exprs) {
        if (isExpressionNewlyMatched(prevs, new_, expr)) {
            result.push_back(expr);
        }
    }
    return result;
}

expression_vector Planner::getNewlyMatchedExprs(const SubqueryGraph& prev,
    const SubqueryGraph& new_, const expression_vector& exprs) {
    return getNewlyMatchedExprs(std::vector<SubqueryGraph>{prev}, new_, exprs);
}

expression_vector Planner::getNewlyMatchedExprs(const SubqueryGraph& leftPrev,
    const SubqueryGraph& rightPrev, const SubqueryGraph& new_, const expression_vector& exprs) {
    return getNewlyMatchedExprs(std::vector<SubqueryGraph>{leftPrev, rightPrev}, new_, exprs);
}

} // namespace planner
} // namespace kuzu
