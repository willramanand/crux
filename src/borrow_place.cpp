#include "borrow_place.hpp"

namespace crux::borrow_place {

uint32_t PlaceIndex::add_loan(Root root, const std::vector<size_t>& fields, bool exclusive) {
    charge(1 + fields.size());
    auto [found, fresh] = roots.try_emplace(root, static_cast<uint32_t>(nodes.size()));
    if (fresh) {
        nodes.emplace_back();
    }
    uint32_t at = found->second;
    std::vector<uint32_t> path{at};
    for (const size_t label : fields) {
        const uint32_t next = child(at, label);
        if (next == UINT32_MAX) {
            if (nodes.size() >= UINT32_MAX) {
                throw std::length_error("internal error: borrow place index exhausted");
            }
            const auto id = static_cast<uint32_t>(nodes.size());
            edges.emplace(Edge{at, label}, id);
            Node node;
            node.parent = at;
            node.label = label;
            node.origin_label = origin(label);
            nodes.push_back(node);
            at = id;
        } else {
            at = next;
        }
        path.push_back(at);
    }
    nodes[at].at.add(exclusive);
    for (const uint32_t id : path) {
        nodes[id].subtree.add(exclusive);
        if (nodes[id].origin_label) {
            nodes[nodes[id].parent].origin_children.add(exclusive);
        }
    }
    return at;
}

uint64_t PlaceIndex::overlapping(Root root, const std::vector<size_t>& fields,
                                 bool exclusive_only) const {
    const auto found = roots.find(root);
    if (found == roots.end()) {
        return 0;
    }
    charge(1 + fields.size());
    uint32_t at = found->second;
    uint64_t total = 0;
    for (const size_t label : fields) {
        const auto& node = nodes[at];
        // A loan on a prefix of the place overlaps it.
        total += node.at.of(exclusive_only);
        const uint32_t next = child(at, label);
        if (origin(label)) {
            // A returned origin may designate any subplace: every loan below a sibling overlaps;
            // the same origin compares the rest of the path.
            total += node.subtree.of(exclusive_only) - node.at.of(exclusive_only);
            if (next == UINT32_MAX) {
                return total;
            }
            total -= nodes[next].subtree.of(exclusive_only);
        } else {
            // A loan through a returned origin here differs from `label`: it overlaps.
            total += node.origin_children.of(exclusive_only);
        }
        if (next == UINT32_MAX) {
            return total;
        }
        at = next;
    }
    // Loans on the place itself and on every extension of it.
    return total + nodes[at].subtree.of(exclusive_only);
}

} // namespace crux::borrow_place
