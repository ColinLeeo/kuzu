#include "planner/join_order/join_order_util.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace kuzu {
namespace planner {

static uint64_t multiplyAndSaturate(uint64_t value, double multiplier) {
    auto product = static_cast<long double>(value) * static_cast<long double>(multiplier);
    if (!std::isfinite(product) || product >= std::numeric_limits<uint64_t>::max()) {
        return std::numeric_limits<uint64_t>::max();
    }
    return std::max<uint64_t>(1, static_cast<uint64_t>(std::ceil(product)));
}

uint64_t JoinOrderUtil::getJoinKeysFlatCardinality(const binder::expression_vector& joinNodeIDs,
    const LogicalOperator& buildOp) {
    auto schema = buildOp.getSchema();
    f_group_pos_set unFlatGroupsPos;
    for (auto& joinID : joinNodeIDs) {
        auto groupPos = schema->getGroupPos(*joinID);
        if (!schema->getGroup(groupPos)->isFlat()) {
            unFlatGroupsPos.insert(groupPos);
        }
    }
    auto cardinality = buildOp.getCardinality();
    for (auto groupPos : unFlatGroupsPos) {
        cardinality *= schema->getGroup(groupPos)->getMultiplier();
    }
    return cardinality;
}

uint64_t JoinOrderUtil::getFullyFlatCardinality(const LogicalOperator& op) {
    auto cardinality = op.getCardinality();
    auto schema = op.getSchema();
    for (auto groupPos = 0u; groupPos < schema->getNumGroups(); ++groupPos) {
        auto group = schema->getGroup(groupPos);
        if (!group->isFlat()) {
            cardinality = multiplyAndSaturate(cardinality, group->getMultiplier());
        }
    }
    return cardinality;
}

uint64_t JoinOrderUtil::getFactorizedCardinality(uint64_t fullCardinality,
    const LogicalOperator& op) {
    long double multiplier = 1.0;
    auto schema = op.getSchema();
    for (auto groupPos = 0u; groupPos < schema->getNumGroups(); ++groupPos) {
        auto group = schema->getGroup(groupPos);
        if (group->isFlat()) {
            continue;
        }
        auto groupMultiplier = static_cast<long double>(group->getMultiplier());
        if (!std::isfinite(groupMultiplier) || groupMultiplier <= 0) {
            return std::max<uint64_t>(1, fullCardinality);
        }
        multiplier *= groupMultiplier;
        if (!std::isfinite(multiplier)) {
            return 1;
        }
    }
    auto factorized = std::ceil(static_cast<long double>(fullCardinality) / multiplier);
    if (!std::isfinite(factorized) || factorized >= std::numeric_limits<uint64_t>::max()) {
        return std::numeric_limits<uint64_t>::max();
    }
    return std::max<uint64_t>(1, static_cast<uint64_t>(factorized));
}

} // namespace planner
} // namespace kuzu
