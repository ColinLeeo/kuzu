#pragma once

#include "planner/operator/logical_operator.h"

namespace kuzu {
namespace planner {

struct JoinOrderUtil {
    // Although we do not flatten join key in Build operator computation. We still need to perform
    // cardinality and cost estimation based on their flat cardinality.
    static uint64_t getJoinKeysFlatCardinality(const binder::expression_vector& joinNodeIDs,
        const LogicalOperator& buildOp);

    // Reconstruct the cardinality obtained by flattening every factorization group.
    static uint64_t getFullyFlatCardinality(const LogicalOperator& op);

    // Convert a full-subgraph cardinality into the factorized cardinality carried by
    // an operator while retaining the operator's existing group multipliers.
    static uint64_t getFactorizedCardinality(uint64_t fullCardinality, const LogicalOperator& op);
};

} // namespace planner
} // namespace kuzu
