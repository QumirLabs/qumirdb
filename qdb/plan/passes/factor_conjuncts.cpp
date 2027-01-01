#include "factor_conjuncts.h"

#include "flatten_conjuncts.h"
#include "flatten_disjuncts.h"

#include <qumir/parser/core/printer.h>

#include <algorithm>
#include <string>
#include <unordered_set>
#include <vector>

namespace NQdb {

using namespace NQumir::NAst;

namespace {

bool IsCommutative(const TOperator& op) {
    return op == "==" || op == "!=" || op == "&&" || op == "||" || op == "+" || op == "*";
}

} // namespace

std::string ExprKey(const TExprPtr& expr) {
    if (auto binary = TMaybeNode<TBinaryExpr>(expr)) {
        auto node = binary.Cast();
        std::string left = ExprKey(node->Left());
        std::string right = ExprKey(node->Right());
        if (IsCommutative(node->Operator) && right < left) {
            std::swap(left, right);
        }
        return "(" + node->Operator.ToString() + " " + left + " " + right + ")";
    }
    return NCore::PrintAst(expr);
}

TFactoredBranches FactorBranches(std::vector<std::vector<TExprPtr>> branches) {
    std::vector<std::unordered_set<std::string>> keysPer;
    keysPer.reserve(branches.size());
    for (const auto& atoms : branches) {
        auto& keys = keysPer.emplace_back();
        for (const auto& atom : atoms) {
            keys.insert(ExprKey(atom));
        }
    }

    TFactoredBranches result;
    std::unordered_set<std::string> commonKeys;
    for (const auto& atom : branches.front()) {
        std::string key = ExprKey(atom);
        if (!commonKeys.contains(key) && std::ranges::all_of(keysPer, [&](const auto& keys) {
            return keys.contains(key);
        })) {
            result.Common.push_back(atom);
            commonKeys.insert(std::move(key));
        }
    }
    for (auto& atoms : branches) {
        std::erase_if(atoms, [&](const TExprPtr& atom) {
            return commonKeys.contains(ExprKey(atom));
        });
    }
    result.Rest = std::move(branches);
    return result;
}

TExprPtr AnyRest(const TFactoredBranches& factored) {
    std::vector<TExprPtr> parts;
    std::unordered_set<std::string> seen;
    for (const auto& rest : factored.Rest) {
        if (rest.empty()) {
            return nullptr;
        }
        auto part = Combine(rest, TOperator("&&"));
        if (seen.insert(ExprKey(part)).second) {
            parts.push_back(std::move(part));
        }
    }
    return Combine(parts, TOperator("||"));
}

void FactorConjuncts(const TExprPtr& expr, std::vector<TExprPtr>& out) {
    std::vector<TExprPtr> conjuncts;
    FlattenConjuncts(expr, conjuncts);

    for (const auto& conj : conjuncts) {
        std::vector<TExprPtr> disjuncts;
        FlattenDisjuncts(conj, disjuncts);
        if (disjuncts.size() < 2) {
            out.push_back(conj);
            continue;
        }

        // Atoms of every disjunct.
        std::vector<std::vector<TExprPtr>> atomsPer;
        atomsPer.reserve(disjuncts.size());
        for (const auto& disjunct : disjuncts) {
            std::vector<TExprPtr> atoms;
            FlattenConjuncts(disjunct, atoms);
            atomsPer.push_back(std::move(atoms));
        }

        auto factored = FactorBranches(std::move(atomsPer));
        if (factored.Common.empty()) {
            out.push_back(conj);
            continue;
        }

        // Hoist the common atoms as conjuncts.
        for (const auto& atom : factored.Common) {
            out.push_back(atom);
        }

        if (auto any = AnyRest(factored)) {
            out.push_back(std::move(any));
        }
    }
}

} // namespace NQdb
