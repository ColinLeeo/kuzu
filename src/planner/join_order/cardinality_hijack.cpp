#include "planner/join_order/cardinality_hijack.h"

#include <algorithm>
#include <fstream>
#include <map>

#include "binder/expression/node_expression.h"
#include "binder/expression/rel_expression.h"
#include "binder/query/query_graph.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/table_catalog_entry.h"
#include "common/exception/runtime.h"
#include "json.hpp"
#include "main/client_context.h"

using namespace kuzu::binder;
using namespace kuzu::common;

namespace kuzu {
namespace planner {

CardinalityHijacker::CardinalityHijacker(main::ClientContext* context) : context{context} {
    auto overrideFile = main::ClientContext::getEnvVariable("KUZU_CARD_OVERRIDE_FILE");
    auto subgraphCardinalityFile =
        main::ClientContext::getEnvVariable("KUZU_SUBGRAPH_CARDINALITY_FILE");
    if (!overrideFile.empty() && !subgraphCardinalityFile.empty()) {
        throw RuntimeException("KUZU_CARD_OVERRIDE_FILE and KUZU_SUBGRAPH_CARDINALITY_FILE "
                               "cannot be enabled together.");
    }
    if (!overrideFile.empty()) {
        loadCardinalities(overrideFile);
        overrideEnabled = true;
    } else if (!subgraphCardinalityFile.empty()) {
        loadCardinalities(subgraphCardinalityFile);
        subgraphCardinalityEnabled = true;
    }
    requireSubgraphCardinalityCoverage =
        main::ClientContext::getEnvVariable("KUZU_REQUIRE_SUBGRAPH_CARDINALITY_COVERAGE") == "1";
    discoverSubgraphCardinalityCoverage =
        main::ClientContext::getEnvVariable("KUZU_DISCOVER_SUBGRAPH_CARDINALITY_COVERAGE") == "1";
    if (requireSubgraphCardinalityCoverage && !subgraphCardinalityEnabled) {
        throw RuntimeException("KUZU_REQUIRE_SUBGRAPH_CARDINALITY_COVERAGE requires "
                               "KUZU_SUBGRAPH_CARDINALITY_FILE.");
    }
    logDir = main::ClientContext::getEnvVariable("KUZU_CARD_LOG_DIR");
    traceEnabled = !logDir.empty();
    if (discoverSubgraphCardinalityCoverage && !subgraphCardinalityEnabled) {
        throw RuntimeException("KUZU_DISCOVER_SUBGRAPH_CARDINALITY_COVERAGE requires "
                               "KUZU_SUBGRAPH_CARDINALITY_FILE.");
    }
    if (discoverSubgraphCardinalityCoverage && !traceEnabled) {
        throw RuntimeException("KUZU_DISCOVER_SUBGRAPH_CARDINALITY_COVERAGE requires "
                               "KUZU_CARD_LOG_DIR.");
    }
    if (discoverSubgraphCardinalityCoverage && requireSubgraphCardinalityCoverage) {
        throw RuntimeException("KUZU_DISCOVER_SUBGRAPH_CARDINALITY_COVERAGE cannot be combined "
                               "with KUZU_REQUIRE_SUBGRAPH_CARDINALITY_COVERAGE.");
    }
}

std::string CardinalityHijacker::makeSignature(const std::vector<std::string>& nodeVars,
    const std::vector<std::string>& nodeLabels, const std::vector<std::string>& edgeVars,
    const std::vector<std::string>& edgeLabels, std::vector<std::string> appliedPredicateVars) {
    std::vector<std::string> nodes;
    // An edge set already determines all endpoint nodes in a connected query graph. DP can
    // represent the same edge set with different endpoint node selectors depending on how the
    // candidate was constructed; those representations must share one full-subgraph cardinality.
    if (edgeLabels.empty()) {
        nodes.reserve(nodeLabels.size());
        for (auto i = 0u; i < nodeLabels.size(); i++) {
            auto var = i < nodeVars.size() ? nodeVars[i] : std::string();
            nodes.push_back(var + ":" + nodeLabels[i]);
        }
        std::sort(nodes.begin(), nodes.end());
    }
    std::vector<std::string> edges;
    edges.reserve(edgeLabels.size());
    for (auto i = 0u; i < edgeLabels.size(); i++) {
        auto var = i < edgeVars.size() ? edgeVars[i] : std::string();
        edges.push_back(var + ":" + edgeLabels[i]);
    }
    std::sort(edges.begin(), edges.end());
    std::string sig;
    for (auto& n : nodes) {
        sig += n;
        sig += ";";
    }
    sig += "|";
    for (auto& e : edges) {
        sig += e;
        sig += ";";
    }
    std::sort(appliedPredicateVars.begin(), appliedPredicateVars.end());
    appliedPredicateVars.erase(
        std::unique(appliedPredicateVars.begin(), appliedPredicateVars.end()),
        appliedPredicateVars.end());
    sig += "#pred:";
    for (auto& var : appliedPredicateVars) {
        sig += var;
        sig += ";";
    }
    return sig;
}

std::string CardinalityHijacker::labelOf(const table_id_vector_t& tableIDs) const {
    auto* catalog = context->getCatalog();
    auto* transaction = context->getTransaction();
    std::vector<std::string> names;
    names.reserve(tableIDs.size());
    for (auto tableID : tableIDs) {
        names.push_back(catalog->getTableCatalogEntry(transaction, tableID)->getName());
    }
    // Sort so multi-label patterns produce a deterministic label regardless of table order.
    std::sort(names.begin(), names.end());
    std::string result;
    for (auto i = 0u; i < names.size(); i++) {
        if (i > 0) {
            result += "+";
        }
        result += names[i];
    }
    return result;
}

CardinalityHijacker::SubgraphInfo CardinalityHijacker::describe(
    const SubqueryGraph& subgraph) const {
    SubgraphInfo info;
    auto& queryGraph = subgraph.queryGraph;
    for (auto i = 0u; i < queryGraph.getNumQueryNodes(); i++) {
        if (!subgraph.queryNodesSelector[i]) {
            continue;
        }
        auto node = queryGraph.getQueryNode(i);
        info.nodeVars.push_back(node->getVariableName());
        info.nodeLabels.push_back(labelOf(node->getTableIDs()));
    }
    for (auto i = 0u; i < queryGraph.getNumQueryRels(); i++) {
        if (!subgraph.queryRelsSelector[i]) {
            continue;
        }
        auto rel = queryGraph.getQueryRel(i);
        info.edgeVars.push_back(rel->getVariableName());
        info.edgeLabels.push_back(labelOf(rel->getTableIDs()));
        info.endpoints.push_back(
            rel->getSrcNode()->getVariableName() + "->" + rel->getDstNode()->getVariableName());
    }
    return info;
}

std::optional<cardinality_t> CardinalityHijacker::lookupOverride(
    const SubqueryGraph& subgraph) const {
    auto info = describe(subgraph);
    auto sig = makeSignature(info.nodeVars, info.nodeLabels, info.edgeVars, info.edgeLabels);
    auto it = cardinalityMap.find(sig);
    if (it == cardinalityMap.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<cardinality_t> CardinalityHijacker::lookupSubgraphCardinality(
    const SubqueryGraph& subgraph, const std::vector<std::string>& appliedPredicateVars) const {
    if (!subgraphCardinalityEnabled) {
        return std::nullopt;
    }
    auto info = describe(subgraph);
    auto signature = makeSignature(info.nodeVars, info.nodeLabels, info.edgeVars, info.edgeLabels,
        appliedPredicateVars);
    auto it = cardinalityMap.find(signature);
    if (it == cardinalityMap.end() && requireSubgraphCardinalityCoverage) {
        throw RuntimeException(
            "Missing required external cardinality for subgraph signature '" + signature + "'.");
    }
    return it == cardinalityMap.end() ? std::nullopt : std::optional<cardinality_t>{it->second};
}

void CardinalityHijacker::recordMissingSubgraphCardinality(const SubqueryGraph& subgraph,
    const std::vector<std::string>& appliedPredicateVars) {
    if (!discoverSubgraphCardinalityCoverage) {
        return;
    }
    auto info = describe(subgraph);
    auto signature = makeSignature(info.nodeVars, info.nodeLabels, info.edgeVars, info.edgeLabels,
        appliedPredicateVars);
    if (!missingSubgraphSignatures.insert(signature).second) {
        return;
    }
    TraceEntry entry;
    entry.level = subgraph.getTotalNumVariables();
    entry.info = std::move(info);
    entry.appliedPredicateVars = appliedPredicateVars;
    entry.missingExternalCardinality = true;
    traceEntries.push_back(std::move(entry));
}

void CardinalityHijacker::recordSubgraph(const SubqueryGraph& subgraph, uint32_t level,
    std::vector<std::string> appliedPredicateVars, cardinality_t cardinality, cardinality_t minCard,
    cardinality_t maxCard, cardinality_t fullCardinality, cardinality_t minFullCard,
    cardinality_t maxFullCard, uint32_t planCount) {
    TraceEntry entry;
    entry.level = level;
    entry.info = describe(subgraph);
    entry.appliedPredicateVars = std::move(appliedPredicateVars);
    entry.cardinality = cardinality;
    entry.minCard = minCard;
    entry.maxCard = maxCard;
    entry.fullCardinality = fullCardinality;
    entry.minFullCard = minFullCard;
    entry.maxFullCard = maxFullCard;
    entry.planCount = planCount;
    traceEntries.push_back(std::move(entry));
}

void CardinalityHijacker::loadCardinalities(const std::string& filePath) {
    std::ifstream in(filePath);
    if (!in.is_open()) {
        throw RuntimeException("Cardinality file could not be opened: " + filePath);
    }
    nlohmann::json root;
    try {
        in >> root;
    } catch (const std::exception& e) {
        throw RuntimeException("Failed to parse cardinality file " + filePath + ": " + e.what());
    }
    auto collectionName = root.contains("cardinalities") ? "cardinalities" : "overrides";
    if (!root.contains(collectionName)) {
        throw RuntimeException(
            "Cardinality file must contain 'cardinalities' or 'overrides': " + filePath);
    }
    for (auto& entry : root[collectionName]) {
        auto valueName = entry.contains("cardinality") ? "cardinality" : "your_cardinality";
        if (!entry.contains(valueName)) {
            continue;
        }
        auto nodeLabels = entry.value("nodes", std::vector<std::string>{});
        auto nodeVars = entry.value("node_vars", std::vector<std::string>{});
        auto edgeLabels = entry.value("edges", std::vector<std::string>{});
        auto edgeVars = entry.value("edge_vars", std::vector<std::string>{});
        auto appliedPredicateVars =
            entry.value("applied_predicate_vars", std::vector<std::string>{});
        auto card = entry[valueName].get<cardinality_t>();
        auto sig = makeSignature(nodeVars, nodeLabels, edgeVars, edgeLabels, appliedPredicateVars);
        // Clamp to >=1, mirroring the built-in estimator's atLeastOne(). An
        // override of 0 (e.g. miniGU estimating an empty predicated subgraph)
        // would otherwise break the planner on cyclic/intersect patterns.
        card = std::max<cardinality_t>(card, 1);
        if (cardinalityMap.contains(sig) && cardinalityMap.at(sig) != card) {
            throw RuntimeException(
                "Conflicting cardinalities for signature '" + sig + "' in " + filePath);
        }
        cardinalityMap[sig] = card;
    }
    if (cardinalityMap.empty()) {
        throw RuntimeException("Cardinality file contains no usable entries: " + filePath);
    }
}

void CardinalityHijacker::flushTrace() {
    if (!traceEnabled || traceEntries.empty()) {
        traceEntries.clear();
        missingSubgraphSignatures.clear();
        return;
    }
    std::map<uint32_t, nlohmann::json> levels; // ordered by level for stable output
    for (auto& e : traceEntries) {
        nlohmann::json nodes = nlohmann::json::array();
        for (auto i = 0u; i < e.info.nodeVars.size(); i++) {
            nodes.push_back({{"var", e.info.nodeVars[i]}, {"label", e.info.nodeLabels[i]}});
        }
        nlohmann::json edges = nlohmann::json::array();
        for (auto i = 0u; i < e.info.edgeVars.size(); i++) {
            edges.push_back({{"var", e.info.edgeVars[i]}, {"label", e.info.edgeLabels[i]},
                {"endpoint", e.info.endpoints[i]}});
        }
        nlohmann::json sg;
        sg["nodes"] = nodes;
        sg["edges"] = edges;
        sg["applied_predicate_vars"] = e.appliedPredicateVars;
        sg["cardinality"] = e.cardinality;
        sg["cardinality_min"] = e.minCard;
        sg["cardinality_max"] = e.maxCard;
        sg["full_cardinality"] = e.fullCardinality;
        sg["full_cardinality_min"] = e.minFullCard;
        sg["full_cardinality_max"] = e.maxFullCard;
        sg["plan_count"] = e.planCount;
        sg["external_cardinality_missing"] = e.missingExternalCardinality;
        if (!levels.contains(e.level)) {
            levels[e.level] = nlohmann::json::array();
        }
        levels[e.level].push_back(std::move(sg));
    }
    nlohmann::json levelsJson = nlohmann::json::object();
    for (auto& [level, sgs] : levels) {
        levelsJson[std::to_string(level)] = {{"num_unique_subgraphs", sgs.size()},
            {"subgraphs", sgs}};
    }
    nlohmann::json out;
    out["levels"] = levelsJson;
    out["total_unique_subgraphs"] = traceEntries.size();

    auto path = logDir + "/sg_trace_" + std::to_string(traceFileSeq++) + ".json";
    std::ofstream ofs(path);
    if (ofs.is_open()) {
        ofs << out.dump(2);
    }
    traceEntries.clear();
    missingSubgraphSignatures.clear();
}

} // namespace planner
} // namespace kuzu
