#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types/types.h"

namespace kuzu {
namespace main {
class ClientContext;
} // namespace main
namespace binder {
struct SubqueryGraph;
} // namespace binder

namespace planner {

// Experimental hook for cardinality-estimation research. Controlled by these env vars:
//   * KUZU_CARD_OVERRIDE_FILE - if set, load a JSON file of externally-computed
//     cardinalities and force them onto the matching DP subgraphs, so an external
//     estimator drives Kuzu's join-order search instead of the built-in estimator.
//   * KUZU_CARD_LOG_DIR - if set, dump every DP subgraph together with Kuzu's own
//     cardinality estimate to a JSON trace file (the input for the external estimator).
//   * KUZU_SUBGRAPH_CARDINALITY_FILE - load plan-independent full-subgraph cardinalities keyed by
//     structural subgraph and materialized predicate variables. Each value is converted to the
//     factorized cardinality required by the candidate plan's schema, then consumed by Kuzu's
//     unchanged cost model, pruning, and SIP logic.
//   * KUZU_REQUIRE_SUBGRAPH_CARDINALITY_COVERAGE - when set to 1, fail planning if a DP subgraph
//     is absent from KUZU_SUBGRAPH_CARDINALITY_FILE instead of falling back to the native estimate.
//   * KUZU_DISCOVER_SUBGRAPH_CARDINALITY_COVERAGE - when set to 1, permit missing entries to retain
//     their native estimate so an EXPLAIN trace can discover the closure of states requested under
//     the supplied external cardinalities. This explicit discovery-only mode requires both a
//     subgraph-cardinality file and a trace directory, and cannot be combined with strict coverage.
// Both paths use the SAME subgraph signature (makeSignature), so a value dumped by the
// trace can be matched back on override. See kuzu_experiment_manual.md.
class CardinalityHijacker {
public:
    explicit CardinalityHijacker(main::ClientContext* context);

    bool hasOverride() const { return overrideEnabled; }
    bool hasSubgraphCardinality() const { return subgraphCardinalityEnabled; }
    bool hasTrace() const { return traceEnabled; }
    bool allowsSubgraphCardinalityDiscoveryFallback() const {
        return discoverSubgraphCardinalityCoverage;
    }

    // Returns the cardinality for `subgraph`, or nullopt on miss.
    std::optional<common::cardinality_t> lookupOverride(
        const binder::SubqueryGraph& subgraph) const;
    std::optional<common::cardinality_t> lookupSubgraphCardinality(
        const binder::SubqueryGraph& subgraph,
        const std::vector<std::string>& appliedPredicateVars) const;

    // Record a provider miss at candidate-construction time. Some candidates are pruned before
    // the final DP-table trace is collected, so discovery cannot infer these misses afterwards.
    void recordMissingSubgraphCardinality(const binder::SubqueryGraph& subgraph,
        const std::vector<std::string>& appliedPredicateVars);

    // Append one subgraph observation to the in-memory trace. `cardinality` is the
    // estimate carried by the lowest-cost plan; min/max span all plans of the subgraph.
    void recordSubgraph(const binder::SubqueryGraph& subgraph, uint32_t level,
        std::vector<std::string> appliedPredicateVars, common::cardinality_t cardinality,
        common::cardinality_t minCard, common::cardinality_t maxCard,
        common::cardinality_t fullCardinality, common::cardinality_t minFullCard,
        common::cardinality_t maxFullCard, uint32_t planCount);

    // Flush the accumulated trace to KUZU_CARD_LOG_DIR and reset it.
    void flushTrace();

    // Canonical subgraph signature. MUST stay byte-identical between the trace dump and
    // the override lookup (and the Python side that builds the override file). An edgeful
    // connected subgraph is identified by its relationship variables and labels plus the query
    // variables whose predicates have materialized. An edge-less singleton is identified by its
    // node. Physical DP node selectors without predicates remain construction details.
    static std::string makeSignature(const std::vector<std::string>& nodeVars,
        const std::vector<std::string>& nodeLabels, const std::vector<std::string>& edgeVars,
        const std::vector<std::string>& edgeLabels,
        std::vector<std::string> appliedPredicateVars = {});

private:
    struct SubgraphInfo {
        std::vector<std::string> nodeVars;
        std::vector<std::string> nodeLabels;
        std::vector<std::string> edgeVars;
        std::vector<std::string> edgeLabels;
        std::vector<std::string> endpoints; // "src->dst" per edge, aligned with edgeVars
    };
    struct TraceEntry {
        uint32_t level = 0;
        SubgraphInfo info;
        std::vector<std::string> appliedPredicateVars;
        common::cardinality_t cardinality = 0;
        common::cardinality_t minCard = 0;
        common::cardinality_t maxCard = 0;
        common::cardinality_t fullCardinality = 0;
        common::cardinality_t minFullCard = 0;
        common::cardinality_t maxFullCard = 0;
        uint32_t planCount = 0;
        bool missingExternalCardinality = false;
    };

    SubgraphInfo describe(const binder::SubqueryGraph& subgraph) const;
    std::string labelOf(const common::table_id_vector_t& tableIDs) const;
    void loadCardinalities(const std::string& filePath);

private:
    main::ClientContext* context;
    bool overrideEnabled = false;
    bool subgraphCardinalityEnabled = false;
    bool requireSubgraphCardinalityCoverage = false;
    bool discoverSubgraphCardinalityCoverage = false;
    bool traceEnabled = false;
    std::string logDir;
    uint64_t traceFileSeq = 0;
    std::unordered_map<std::string, common::cardinality_t> cardinalityMap;
    std::unordered_set<std::string> missingSubgraphSignatures;
    std::vector<TraceEntry> traceEntries;
};

} // namespace planner
} // namespace kuzu
