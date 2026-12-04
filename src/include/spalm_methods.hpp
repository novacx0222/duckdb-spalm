//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb-spalm/src/include/spalm_methods.hpp
//
//
//===----------------------------------------------------------------------===//
#pragma once

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector.hpp"

#include <algorithm>
#include <string>
#include <utility>

namespace duckdb {

// SET spalm_methods: the init_method of single SPALM operators, named by the
// tables below them, for example
//   'R+S=dense_bm_inner_kernel, R+S+T=sparse_sparse_output'.
// An operator that is not named uses the init_method of spalm.conf. The tables
// name an operator whatever the order of the sides of its join, unlike a
// position in the plan.
struct SpalmMethodChoice {
	// The tables below the operator: lower case, sorted, joined by '+'
	std::string relations;
	// From spalm_methods if `forced`; "" for auto
	std::string method;
	bool forced = false;
};

// The init_method values of the library (slice_decision.cpp) and of the
// wrapper (ResolveSpalmMethod), and "auto" for no init_method.
inline bool IsSpalmMethod(const std::string &method) {
	static const char *const methods[] = {
	    "auto",
	    "sparse",
	    "sparse_sparse_output",
	    "FORCE_MKL_SPARSE",
	    "FORCE_MKL_SPARSE_SPARSE_OUTPUT",
	    "FORCE_MKL_DENSE",
	    "dense_bm_inner_kernel",
	    "dense_left_spmm_inner_kernel",
	    "dense_right_spmm_inner_kernel",
	    "dense",
	    "no_fallback",
	    "no_fallback_sparse_output",
	    "no_threshold",
	    "no_features"
	};
	for (auto name : methods) {
		if (method == name) {
			return true;
		}
	}
	return false;
}

// 'S + R' and 'r+s' are the same operator: names are trimmed, in lower case
// and sorted. A table that is read twice is named twice.
inline std::string SpalmRelationKey(vector<std::string> names) {
	for (auto &name : names) {
		StringUtil::Trim(name);
		name = StringUtil::Lower(name);
	}
	std::sort(names.begin(), names.end());
	return StringUtil::Join(names, "+");
}

// Reads 'tables=method, ...' (',' or ';' between the entries; '' for none).
// Returns false and sets `error` unless every entry has tables and a known
// method, and no tables come twice.
inline bool
ParseSpalmMethods(const std::string &text, vector<std::pair<std::string, std::string>> &entries, std::string &error) {
	entries.clear();
	std::string normalized = text;
	std::replace(normalized.begin(), normalized.end(), ';', ',');
	for (auto entry : StringUtil::Split(normalized, ',')) {
		StringUtil::Trim(entry);
		if (entry.empty()) {
			continue;
		}
		const auto equals = entry.find('=');
		if (equals == std::string::npos) {
			error = "'" + entry + "' is not tables=method";
			return false;
		}
		auto method = entry.substr(equals + 1);
		StringUtil::Trim(method);
		if (!IsSpalmMethod(method)) {
			error = "unknown method '" + method + "' in '" + entry + "'";
			return false;
		}
		vector<std::string> names;
		for (auto &name : StringUtil::Split(entry.substr(0, equals), '+')) {
			auto trimmed = name;
			StringUtil::Trim(trimmed);
			if (trimmed.empty()) {
				error = "an empty table name in '" + entry + "'";
				return false;
			}
			names.push_back(trimmed);
		}
		if (names.empty()) {
			error = "no tables in '" + entry + "'";
			return false;
		}
		auto key = SpalmRelationKey(names);
		for (auto &previous : entries) {
			if (previous.first == key) {
				error = "the tables " + key + " come twice";
				return false;
			}
		}
		entries.emplace_back(std::move(key), std::move(method));
	}
	return true;
}

} // namespace duckdb
