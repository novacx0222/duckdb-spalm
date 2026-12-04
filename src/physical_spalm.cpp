#include "physical_spalm.hpp"
#include "result_storage.hpp"
#include "sparse_result.hpp"
#include "csr_sort.hpp"
#include "csr_build.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/execution/operator/join/physical_join.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/parallel/task_scheduler.hpp"

#include <dlfcn.h>
#include <iostream>
#include <climits>
#include <cmath>
#include <algorithm>
#include <exception>
#include <omp.h>
#include <atomic>
#include <fstream>
#include <sstream>
#include <dirent.h>
#include <mutex>
#include <unordered_map>
#include <string>
#include <chrono>
#include <functional>

namespace duckdb {

using SpalmClock = std::chrono::steady_clock;

static double ElapsedMs(SpalmClock::time_point begin, SpalmClock::time_point end = SpalmClock::now()) {
	return std::chrono::duration<double, std::milli>(end - begin).count();
}

// One timing line per stage, "[<name>] <milliseconds> ms", the same format as
// the native library. Phase 1 is the build (sink) side R, phase 2 the probe
// side S; nested totals overlap and must not be added together.
static void PrintStage(const std::string &name, double ms) {
	printf("[%s] %.6f ms\n", name.c_str(), ms);
}

// An exception escaping an OpenMP region calls std::terminate and takes
// DuckDB down (e.g. FetchChunk failing to re-pin spilled blocks, or an
// allocation failure). Run each loop body through Run(), then call Rethrow()
// after the region. Iterations after the first error are skipped.
class OmpErrors {
public:
	template <class BODY>
	void Run(BODY &&body) {
		if (failed.load(std::memory_order_relaxed)) {
			return;
		}
		try {
			body();
		} catch (...) {
			std::lock_guard<std::mutex> guard(lock);
			if (!error) {
				error = std::current_exception();
			}
			failed.store(true, std::memory_order_relaxed);
		}
	}
	void Rethrow() {
		if (error) {
			std::rethrow_exception(error);
		}
	}

private:
	std::atomic<bool> failed {false};
	std::mutex lock;
	std::exception_ptr error;
};

// An entry takes part in the join only if its join key and value are not
// NULL: SQL drops NULL join keys, and NULL values add nothing to SUM.
static inline bool EntryParticipates(const ValidityMask &key_valid, const ValidityMask &val_valid, idx_t i) {
	return key_valid.RowIsValid(i) && val_valid.RowIsValid(i);
}

// Contiguous chunk range of logical worker `worker` out of `workers`. Both
// CSR passes use the same ranges, so their per-worker counts and write
// offsets agree whatever thread count or schedule OpenMP actually uses.
static void WorkerChunkRange(idx_t num_chunks, int workers, int worker, idx_t &begin, idx_t &end) {
	const idx_t per_worker = num_chunks / workers, extra = num_chunks % workers;
	begin = per_worker * worker + std::min<idx_t>(worker, extra);
	end = begin + per_worker + (static_cast<idx_t>(worker) < extra ? 1 : 0);
}

// CSR entry counts and offsets are int (as in the native API): reject larger
// inputs instead of overflowing the (int) cast.
static int CheckedEntryCount(ColumnDataCollection &data) {
	if (data.Count() > static_cast<idx_t>(INT_MAX)) {
		throw InvalidInputException(
		    "SPALM supports at most %d entries per input (got %llu)", INT_MAX, (unsigned long long)data.Count()
		);
	}
	return static_cast<int>(data.Count());
}

struct SpalmInputMax {
	int max_row = -1; // -1: no participating entries
	int max_key = -1;
};

// Validates one input and returns its largest row ID and join key among the
// participating entries. Both index dense arrays, so NULL row IDs and
// negative or INT_MAX-sized IDs/keys are rejected instead of corrupting
// memory (the maxima used to start at 0, hiding negative values).
static SpalmInputMax
ScanInputMax(ColumnDataCollection &data, int num_threads, idx_t row_idx, idx_t key_idx, idx_t val_idx, bool use_float) {
	const auto &types = data.Types();
	const auto value_type = use_float ? LogicalTypeId::FLOAT : LogicalTypeId::DOUBLE;
	if (types[row_idx].id() != LogicalTypeId::INTEGER || types[key_idx].id() != LogicalTypeId::INTEGER ||
	    types[val_idx].id() != value_type) {
		throw InternalException("SPALM expects INTEGER row/key columns and FLOAT/DOUBLE values");
	}
	std::vector<DataChunk> chunks(num_threads);
	for (auto &chunk : chunks) {
		data.InitializeScanChunk(chunk);
	}
	const idx_t num_chunks = data.ChunkCount();
	int max_row = -1, max_key = -1, invalid = 0;
	OmpErrors errors;
#pragma omp parallel for num_threads(num_threads) schedule(static) reduction(max : max_row, max_key)                   \
    reduction(| : invalid)
	for (idx_t ci = 0; ci < num_chunks; ci++) {
		errors.Run([&] {
			auto &chunk = chunks[omp_get_thread_num()];
			data.FetchChunk(ci, chunk);
			chunk.Flatten();
			const auto rows = FlatVector::GetData<int32_t>(chunk.data[row_idx]);
			const auto keys = FlatVector::GetData<int32_t>(chunk.data[key_idx]);
			const auto &row_valid = FlatVector::Validity(chunk.data[row_idx]);
			const auto &key_valid = FlatVector::Validity(chunk.data[key_idx]);
			const auto &val_valid = FlatVector::Validity(chunk.data[val_idx]);
			for (idx_t i = 0; i < chunk.size(); i++) {
				if (!EntryParticipates(key_valid, val_valid, i)) {
					continue;
				}
				if (!row_valid.RowIsValid(i)) {
					invalid |= 1;
					continue;
				}
				const int row = rows[i], key = keys[i];
				if (row < 0 || key < 0) {
					invalid |= 2;
					continue;
				}
				// M = max_row + 1 and the M + 1 row pointers must fit in int.
				if (row >= INT_MAX - 1 || key >= INT_MAX) {
					invalid |= 4;
					continue;
				}
				max_row = std::max(max_row, row);
				max_key = std::max(max_key, key);
			}
		});
	}
	// Throw outside the OpenMP region; an exception escaping it terminates.
	errors.Rethrow();
	if (invalid & 1) {
		throw InvalidInputException("SPALM does not support NULL row or column IDs");
	}
	if (invalid & 2) {
		throw InvalidInputException("SPALM requires nonnegative row/column IDs and join keys");
	}
	if (invalid & 4) {
		throw InvalidInputException("SPALM row/column IDs and join keys must be below INT_MAX - 1");
	}
	SpalmInputMax result;
	result.max_row = max_row;
	result.max_key = max_key;
	return result;
}

// Requires ScanInputMax to have validated `data`: participating entries
// have non-NULL, in-range row IDs.
template <typename T>
void BuildCSR(
    int *row_ptr, int *col_idx, T *vals, ColumnDataCollection &data, int num_rows, int num_threads, idx_t join_col_idx,
    idx_t agg_col_idx, idx_t val_col_idx, std::vector<DataChunk> &t_chunks, const std::string &phase,
    SpalmDuplicates duplicates
) {
	const auto count_begin = SpalmClock::now();
	auto stage_begin = count_begin;
	// One array of num_rows counts per logical worker, left uninitialized
	// here: each worker zeroes its own array in the count pass, so the
	// zeroing and the first touch are spread over the threads. Later the
	// counts become the worker's write offsets in place.
	auto worker_counts = make_uniq_array_uninitialized<int>(static_cast<size_t>(num_threads) * num_rows);
	PrintStage(phase + "-csr-histogram-allocate", ElapsedMs(stage_begin));
	stage_begin = SpalmClock::now();
	const idx_t num_chunks = data.ChunkCount();

	// Counts and offsets are indexed by logical worker, not by
	// omp_get_thread_num(): the old count and write passes each relied on the
	// default schedule giving the same chunk-to-thread mapping.
	OmpErrors errors;
#pragma omp parallel for num_threads(num_threads) schedule(static, 1)
	for (int worker = 0; worker < num_threads; worker++) {
		errors.Run([&] {
			int *counts = worker_counts.get() + static_cast<size_t>(worker) * num_rows;
			std::fill(counts, counts + num_rows, 0);
			auto &chunk = t_chunks[omp_get_thread_num()];
			idx_t begin, end;
			WorkerChunkRange(num_chunks, num_threads, worker, begin, end);
			for (idx_t ci = begin; ci < end; ci++) {
				data.FetchChunk(ci, chunk);
				chunk.Flatten();
				const auto rows = FlatVector::GetData<int32_t>(chunk.data[agg_col_idx]);
				const auto &key_valid = FlatVector::Validity(chunk.data[join_col_idx]);
				const auto &val_valid = FlatVector::Validity(chunk.data[val_col_idx]);
				for (idx_t i = 0; i < chunk.size(); i++) {
					if (EntryParticipates(key_valid, val_valid, i)) {
						counts[rows[i]]++;
					}
				}
			}
		});
	}
	errors.Rethrow();
	PrintStage(phase + "-csr-row-count", ElapsedMs(stage_begin));
	stage_begin = SpalmClock::now();

	// Row pointers and per-worker offsets, over row ranges in parallel
	// (was three serial passes over num_threads x num_rows cells). The
	// entry order within each row is unchanged: by worker, then in chunk
	// order.
	spalm_input::CountsToOffsets(worker_counts.get(), num_threads, num_rows, row_ptr, num_threads);

	PrintStage(phase + "-csr-prefix-offset", ElapsedMs(stage_begin));
	PrintStage(phase + "-csr-count-total", ElapsedMs(count_begin));

	stage_begin = SpalmClock::now();
#pragma omp parallel for num_threads(num_threads) schedule(static, 1)
	for (int worker = 0; worker < num_threads; worker++) {
		errors.Run([&] {
			int *offsets = worker_counts.get() + static_cast<size_t>(worker) * num_rows;
			auto &chunk = t_chunks[omp_get_thread_num()];
			idx_t begin, end;
			WorkerChunkRange(num_chunks, num_threads, worker, begin, end);
			for (idx_t ci = begin; ci < end; ci++) {
				data.FetchChunk(ci, chunk);
				chunk.Flatten();
				const auto keys = FlatVector::GetData<int32_t>(chunk.data[join_col_idx]);
				const auto rows = FlatVector::GetData<int32_t>(chunk.data[agg_col_idx]);
				const auto values = FlatVector::GetData<T>(chunk.data[val_col_idx]);
				const auto &key_valid = FlatVector::Validity(chunk.data[join_col_idx]);
				const auto &val_valid = FlatVector::Validity(chunk.data[val_col_idx]);
				for (idx_t i = 0; i < chunk.size(); i++) {
					if (!EntryParticipates(key_valid, val_valid, i)) {
						continue;
					}
					const int agg_idx = rows[i];
					const int pos = row_ptr[agg_idx] + offsets[agg_idx]++;
					col_idx[pos] = keys[i];
					vals[pos] = values[i];
				}
			}
		});
	}
	errors.Rethrow();

	PrintStage(phase + "-csr-write", ElapsedMs(stage_begin));

	// Rows already in column order are only checked; the others are sorted
	// with temporary vectors, as before.
	stage_begin = SpalmClock::now();
	const bool check_duplicates = duplicates != SpalmDuplicates::ASSUME_NONE;
	long long unsorted_rows = 0, repeated = 0;
#pragma omp parallel for schedule(dynamic) reduction(+ : unsorted_rows, repeated)
	for (int r = 0; r < num_rows; r++) {
		errors.Run([&] {
			const bool was_sorted =
			    check_duplicates ? spalm_input::SortRowIndices<T>(row_ptr[r], row_ptr[r + 1], col_idx, vals, repeated)
			                     : spalm_input::SortRowIndices<T>(row_ptr[r], row_ptr[r + 1], col_idx, vals);
			if (!was_sorted) {
				unsorted_rows++;
			}
		});
	}
	errors.Rethrow();
	PrintStage(phase + "-csr-sort", ElapsedMs(stage_begin));
	if (check_duplicates) {
		printf("[%s-csr-sort-stats] rows=%d unsorted_rows=%lld duplicates=%lld\n", phase.c_str(), num_rows,
		       unsorted_rows, repeated);
	} else {
		printf("[%s-csr-sort-stats] rows=%d unsorted_rows=%lld\n", phase.c_str(), num_rows, unsorted_rows);
	}

	if (repeated > 0) {
		if (duplicates == SpalmDuplicates::ERROR_ON_ANY) {
			throw InvalidInputException("SPALM input %s has %llu repeated (row, join key) entries", phase,
			                            (unsigned long long)repeated);
		}
		stage_begin = SpalmClock::now();
		spalm_input::MergeRowDuplicates<T>(row_ptr, num_rows, col_idx, vals);
		PrintStage(phase + "-csr-merge", ElapsedMs(stage_begin));
	}
}

SpalmDuplicates ParseSpalmDuplicates(const string &value) {
	const auto mode = StringUtil::Lower(value);
	if (mode == "merge") {
		return SpalmDuplicates::MERGE;
	}
	if (mode == "error") {
		return SpalmDuplicates::ERROR_ON_ANY;
	}
	if (mode == "ignore") {
		return SpalmDuplicates::ASSUME_NONE;
	}
	throw InvalidInputException("spalm_duplicates must be 'merge', 'error' or 'ignore' (got '%s')", value);
}

// Returns a VARCHAR setting registered by the extension, or "" if unset.
static std::string GetSpalmSetting(ClientContext &context, const char *name) {
	Value value;
	if (!context.TryGetCurrentSetting(name, value) || value.IsNull()) {
		return "";
	}
	return value.ToString();
}

struct SpalmConfig {
	std::string path; // file that was read, "" if none
	std::unordered_map<std::string, std::string> values;
};

// Parse the SPALM configuration file into a key->value map. Location, in
// order: SET spalm_conf, $SPALM_CONF, ./spalm.conf. An explicitly configured
// file that cannot be opened is an error; a missing ./spalm.conf is not.
static SpalmConfig ReadSpalmConf(ClientContext &context) {
	SpalmConfig result;
	auto &config = result.values;

	std::string path = GetSpalmSetting(context, "spalm_conf");
	const char *env_path = getenv("SPALM_CONF");
	const bool explicit_path = !path.empty() || env_path;
	if (path.empty()) {
		path = env_path ? env_path : "spalm.conf";
	}

	std::ifstream f(path);
	if (!f.is_open()) {
		if (explicit_path) {
			throw InvalidInputException("spalm: could not open config file: %s", path);
		}
		std::cerr << "spalm: could not open config file: " << path << "\n";
		return result;
	}
	result.path = path;

	std::string line;
	while (std::getline(f, line)) {
		if (line.empty() || line[0] == '#')
			continue;
		auto eq = line.find('=');
		if (eq == std::string::npos)
			continue;
		std::string key = line.substr(0, eq);
		std::string val = line.substr(eq + 1);
		// Trim whitespace
		key.erase(0, key.find_first_not_of(" \t"));
		key.erase(key.find_last_not_of(" \t") + 1);
		val.erase(0, val.find_first_not_of(" \t"));
		val.erase(val.find_last_not_of(" \t") + 1);
		if (!key.empty())
			config[key] = val;
	}
	return result;
}

// Find the first *.so file in a directory.
static std::string FindSoInDir(const std::string &dir) {
	DIR *d = opendir(dir.c_str());
	if (!d) {
		std::cerr << "spalm: cannot open so_dir: " << dir << "\n";
		return "";
	}
	std::string result;
	struct dirent *ent;
	while ((ent = readdir(d)) != nullptr) {
		std::string name = ent->d_name;
		if (name.size() > 3 && name.substr(name.size() - 3) == ".so") {
			result = dir + "/" + name;
			break;
		}
	}
	closedir(d);
	return result;
}

// Native library path: SET spalm_so_dir, else so_dir from the config file.
// A relative so_dir from the file is tried relative to the file's directory
// first, then (as before) relative to the working directory.
static std::string ResolveSpalmLibrary(ClientContext &context, const SpalmConfig &conf) {
	std::string so_dir = GetSpalmSetting(context, "spalm_so_dir");
	if (so_dir.empty()) {
		auto entry = conf.values.find("so_dir");
		if (entry == conf.values.end() || entry->second.empty()) {
			throw InvalidInputException(
			    "spalm: no library directory. SET spalm_so_dir, or set so_dir in spalm.conf "
			    "(location: SET spalm_conf, $SPALM_CONF or ./spalm.conf)"
			);
		}
		so_dir = entry->second;
		const auto slash = conf.path.find_last_of('/');
		if (so_dir[0] != '/' && slash != std::string::npos) {
			const std::string near_conf = conf.path.substr(0, slash + 1) + so_dir;
			DIR *d = opendir(near_conf.c_str());
			if (d) {
				closedir(d);
				so_dir = near_conf;
			}
		}
	}
	const std::string so_path = FindSoInDir(so_dir);
	if (so_path.empty()) {
		throw InvalidInputException("spalm: no .so file found in %s", so_dir);
	}
	return so_path;
}

// spalm() returns 0 on success; the result is valid only then.
using spalm_fn_t = int (*)(
    int, int *, int *, void *, int *, int *, void *, const int, const int, const int, bool, void *, int *, int *,
    void *, int, const char **, const char **
);

// spalm_sparse(): the result as row blocks, for the init_method values with
// sparse output (sparse_result.hpp). Same arguments as spalm() without the
// dense result ones; on success *handle owns the blocks.
using spalm_sparse_fn_t = int (*)(int, int *, int *, void *, int *, int *, void *, const int, const int, const int, int,
                                  const char **, const char **, void **);
using spalm_sparse_blocks_fn_t = const spalm_output::SpalmCsrBlock *(*)(void *, long long *);
using spalm_sparse_free_fn_t = void (*)(void *);
// spalm_sparse_or_dense(): as spalm_sparse(), plus a function the library
// calls (at most once, after its dispatch decision) for the dense result when
// the call is not all SS; *handle then stays null.
using spalm_dense_result_fn_t = void *(*)(void *);
using spalm_sparse_or_dense_fn_t = int (*)(int, int *, int *, void *, int *, int *, void *, const int, const int,
                                           const int, int, const char **, const char **, spalm_dense_result_fn_t,
                                           void *, void **);

struct SpalmLibrary {
	spalm_fn_t spalm = nullptr;
	// The library accepts result_zeroed = 0 (an uninitialized result) and
	// then writes every element (symbol spalm_accepts_unzeroed_result).
	bool accepts_unzeroed_result = false;
	// Sparse output: all three, with the block layout this operator knows
	// (spalm_sparse_result_abi), or none.
	spalm_sparse_fn_t spalm_sparse = nullptr;
	spalm_sparse_blocks_fn_t sparse_blocks = nullptr;
	spalm_sparse_free_fn_t sparse_free = nullptr;
	// Row blocks or a requested dense result (no_fallback_sparse_output);
	// only with the three above.
	spalm_sparse_or_dense_fn_t spalm_sparse_or_dense = nullptr;
};

// The library's request for the dense result (spalm_sparse_or_dense): runs
// the operator's allocation; nothing may cross the C ABI, so an exception is
// kept and rethrown after the call.
struct DenseResultRequest {
	std::function<void *()> allocate;
	std::exception_ptr error;
	bool called = false;
};

static void *ProvideDenseResult(void *ctx) {
	auto &request = *static_cast<DenseResultRequest *>(ctx);
	request.called = true;
	try {
		return request.allocate();
	} catch (...) {
		request.error = std::current_exception();
		return nullptr;
	}
}

// Load (once per path) and return the native entry points. Serialized: the
// cache used to be two unsynchronized statics that concurrent queries could
// race on, and it ignored a changed so_dir until restart. Libraries stay
// loaded for the process lifetime: unloading MKL corrupts its thread pool.
static SpalmLibrary LoadSpalmLibrary(const std::string &so_path) {
	static std::mutex lock;
	static std::unordered_map<std::string, SpalmLibrary> loaded;
	std::lock_guard<std::mutex> guard(lock);
	auto entry = loaded.find(so_path);
	if (entry != loaded.end()) {
		return entry->second;
	}
	void *handle = dlopen(so_path.c_str(), RTLD_LAZY);
	if (!handle) {
		throw InvalidInputException("spalm: cannot open library %s: %s", so_path, dlerror());
	}
	SpalmLibrary library;
	library.spalm = (spalm_fn_t)dlsym(handle, "spalm");
	if (!library.spalm) {
		const std::string error = dlerror();
		dlclose(handle);
		throw InvalidInputException("spalm: symbol 'spalm' not found in %s: %s", so_path, error);
	}
	library.accepts_unzeroed_result = dlsym(handle, "spalm_accepts_unzeroed_result") != nullptr;
	using abi_fn_t = int (*)();
	const auto sparse_abi = (abi_fn_t)dlsym(handle, "spalm_sparse_result_abi");
	if (sparse_abi && sparse_abi() == spalm_output::kSparseResultAbi) {
		library.spalm_sparse = (spalm_sparse_fn_t)dlsym(handle, "spalm_sparse");
		library.sparse_blocks = (spalm_sparse_blocks_fn_t)dlsym(handle, "spalm_sparse_result_blocks");
		library.sparse_free = (spalm_sparse_free_fn_t)dlsym(handle, "spalm_sparse_result_free");
		if (!library.spalm_sparse || !library.sparse_blocks || !library.sparse_free) {
			library.spalm_sparse = nullptr;
			library.sparse_blocks = nullptr;
			library.sparse_free = nullptr;
		} else {
			library.spalm_sparse_or_dense = (spalm_sparse_or_dense_fn_t)dlsym(handle, "spalm_sparse_or_dense");
		}
	}
	loaded[so_path] = library;
	return library;
}

PhysicalSpalm::PhysicalSpalm(
    PhysicalPlan &physical_plan, vector<LogicalType> types, PhysicalOperator &left, PhysicalOperator &right,
    SpalmColumnBindings col_bindings, bool use_float_p, SpalmMethodChoice method_choice_p, idx_t estimated_cardinality
)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), estimated_cardinality),
      rhs_join_idx(col_bindings.rhs_join_idx), rhs_agg_idx(col_bindings.rhs_agg_idx),
      rhs_val_idx(col_bindings.rhs_val_idx), lhs_join_idx(col_bindings.lhs_join_idx),
      lhs_agg_idx(col_bindings.lhs_agg_idx), lhs_val_idx(col_bindings.lhs_val_idx), use_float(use_float_p),
      rhs_output_idx(col_bindings.rhs_output_idx), lhs_output_idx(col_bindings.lhs_output_idx),
      rhs_child_types(right.types), lhs_child_types(left.types), method_choice(std::move(method_choice_p)) {
	children.push_back(left);
	children.push_back(right);
}

InsertionOrderPreservingMap<string> PhysicalSpalm::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["Relations"] = method_choice.relations;
	if (method_choice.forced) {
		result["Method"] = method_choice.method.empty() ? "auto" : method_choice.method;
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
class PhysicalSpalmGlobalState : public GlobalSinkState {
public:
	explicit PhysicalSpalmGlobalState(ClientContext &context, const PhysicalSpalm &op)
	    : use_float(op.GetUseFloat()), lhs_child_types(op.GetLhsChildTypes()), rhs_join_idx(op.GetRhsJoinIdx()),
	      rhs_agg_idx(op.GetRhsAggIdx()), rhs_val_idx(op.GetRhsValIdx()), lhs_join_idx(op.GetLhsJoinIdx()),
	      lhs_agg_idx(op.GetLhsAggIdx()), lhs_val_idx(op.GetLhsValIdx()), context_ref(context),
	      duplicates(ParseSpalmDuplicates(GetSpalmSetting(context, "spalm_duplicates"))),
	      mat_data(make_uniq<ColumnDataCollection>(context, op.GetRhsChildTypes())) {
		mat_data->InitializeAppend(append_state);

		threads = (int)TaskScheduler::GetScheduler(context).NumberOfThreads();

		M = 0;
		K = 0;
		N = 0;

		collect_begin = SpalmClock::now();
	}

	~PhysicalSpalmGlobalState() {
		const auto begin = SpalmClock::now();
		Ri.reset();
		Rk.reset();
		Rv_f.reset();
		Rv_d.reset();
		Sj.reset();
		Sk.reset();
		Sv_f.reset();
		Sv_d.reset();
		const auto result_begin = SpalmClock::now();
		result_f.reset();
		result_d.reset();
		sparse_result.Reset();
		PrintStage("result-deallocate", ElapsedMs(result_begin));
		mat_data.reset();
		PrintStage("wrapper-deallocate", ElapsedMs(begin));
	}

	bool use_float;
	vector<LogicalType> lhs_child_types;
	idx_t rhs_join_idx, rhs_agg_idx, rhs_val_idx;
	idx_t lhs_join_idx, lhs_agg_idx, lhs_val_idx;
	ClientContext &context_ref;
	// Read once, so both inputs of the query use the same mode.
	SpalmDuplicates duplicates;

	const int slice_size = 512;
	const int tile_size_agg_dim = 128;

	int M, K, N;
	int sink_max_join; // max value of join column on sink side

	unique_ptr<int[]> Ri;
	unique_ptr<int[]> Rk;
	unique_ptr<float[]> Rv_f;
	unique_ptr<double[]> Rv_d;

	unique_ptr<int[]> Sj;
	unique_ptr<int[]> Sk;
	unique_ptr<float[]> Sv_f;
	unique_ptr<double[]> Sv_d;

	// Stored (physical) rows of R and S; the result is r_layout.Rows() x
	// s_layout.Rows().
	spalm_output::DenseRowLayout r_layout;
	spalm_output::DenseRowLayout s_layout;
	spalm_output::ResultBuffer<float> result_f;
	spalm_output::ResultBuffer<double> result_d;
	// Sparse output (init_method sparse_sparse_output,
	// FORCE_MKL_SPARSE_SPARSE_OUTPUT, or no_fallback_sparse_output when the
	// library keeps every slice pair on SS): the library's row blocks instead
	// of result_f / result_d, which stay empty. no_fallback_sparse_output
	// clears it when the library asked for the dense result.
	bool sparse_output = false;
	spalm_output::SparseResult sparse_result;

	int threads;

	// Start of collecting the current input (phase 1, then phase 2).
	SpalmClock::time_point collect_begin;
	// When the native call returned; start of the output phase.
	SpalmClock::time_point native_end;
	// The operator's own phases, for [spalm-operator]: Finalize (the first
	// input), Multiply up to native_end (the second input and the call)
	double finalize_ms = 0;
	SpalmClock::time_point multiply_begin;
	std::string requested_method;
	// Time spent merging thread-local inputs, per phase (under `lock`).
	double combine_ms[2] = {0, 0};
	double prepare_ms[2] = {0, 0};

	unique_ptr<ColumnDataCollection> mat_data;
	ColumnDataAppendState append_state;
	mutex lock;
};

class PhysicalSpalmLocalState : public LocalSinkState {
public:
	explicit PhysicalSpalmLocalState(ExecutionContext &context, const PhysicalSpalm &op)
	    : l_mat_data(context.client, op.GetRhsChildTypes()) {
		l_mat_data.InitializeAppend(append_state);
	}

	~PhysicalSpalmLocalState() {
	}

	ColumnDataCollection l_mat_data;
	ColumnDataAppendState append_state;
};

unique_ptr<LocalSinkState> PhysicalSpalm::GetLocalSinkState(ExecutionContext &context) const {
	return make_uniq<PhysicalSpalmLocalState>(context, *this);
}

unique_ptr<GlobalSinkState> PhysicalSpalm::GetGlobalSinkState(ClientContext &context) const {
	return make_uniq<PhysicalSpalmGlobalState>(context, *this);
}

SinkResultType PhysicalSpalm::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &lstate = input.local_state.Cast<PhysicalSpalmLocalState>();
	lstate.l_mat_data.Append(lstate.append_state, chunk);
	return SinkResultType::NEED_MORE_INPUT;
}

SinkCombineResultType PhysicalSpalm::Combine(ExecutionContext &context, OperatorSinkCombineInput &input) const {
	auto &sink = input.global_state.Cast<PhysicalSpalmGlobalState>();
	auto &lstate = input.local_state.Cast<PhysicalSpalmLocalState>();
	lock_guard<mutex> client_guard(sink.lock);
	const auto begin = SpalmClock::now();
	sink.mat_data->Combine(lstate.l_mat_data);
	sink.combine_ms[0] += ElapsedMs(begin);
	return SinkCombineResultType::FINISHED;
}

SinkFinalizeType PhysicalSpalm::Finalize(
    Pipeline &pipeline, Event &event, ClientContext &context, OperatorSinkFinalizeInput &input
) const {
	auto &sink = input.global_state.Cast<PhysicalSpalmGlobalState>();
	const auto prepare_begin = SpalmClock::now();
	// Scanning the build side and sinking it, including the merges below.
	PrintStage("1-collect-input", ElapsedMs(sink.collect_begin, prepare_begin));
	PrintStage("1-combine-input", sink.combine_ms[0]);

	const int sink_nnz = CheckedEntryCount(*sink.mat_data);
	printf(
	    "[SPALM Finalize] mat_data chunk count=%llu, total rows (nnz)=%d\n",
	    (unsigned long long)sink.mat_data->ChunkCount(), sink_nnz
	);

	// Scan the collected data to find max(agg_col) and max(join_col)
	const int num_threads = sink.threads;
	omp_set_num_threads(num_threads);

	auto stage_begin = SpalmClock::now();
	const auto r_max = ScanInputMax(
	    *sink.mat_data, num_threads, sink.rhs_agg_idx, sink.rhs_join_idx, sink.rhs_val_idx, sink.use_float
	);
	PrintStage("1-dimension-scan", ElapsedMs(stage_begin));
	const int M = r_max.max_row + 1; // 0 when no entry participates
	sink.M = M;
	sink.sink_max_join = r_max.max_key;
	printf("[SPALM Finalize] derived M=%d, max_join=%d, nnz=%d\n", M, r_max.max_key, sink_nnz);

	// Allocate sink CSR arrays, all uninitialized. BuildCSR writes every row
	// pointer and the first Ri[M] column/value entries; readers stop at
	// Ri[M], so the uninitialized tail left by non-participating entries is
	// never read.
	stage_begin = SpalmClock::now();
	sink.Ri = make_uniq_array_uninitialized<int>(M + 1);
	sink.Rk = make_uniq_array_uninitialized<int>(sink_nnz);
	if (sink.use_float) {
		sink.Rv_f = make_uniq_array_uninitialized<float>(sink_nnz);
	} else {
		sink.Rv_d = make_uniq_array_uninitialized<double>(sink_nnz);
	}
	PrintStage("1-csr-allocate", ElapsedMs(stage_begin));

	stage_begin = SpalmClock::now();
	std::vector<DataChunk> t_chunks(num_threads);
	for (auto &chunk : t_chunks) {
		sink.mat_data->InitializeScanChunk(chunk);
	}
	PrintStage("1-scan-chunks-prepare", ElapsedMs(stage_begin));

	if (sink.use_float) {
		BuildCSR<float>(
		    sink.Ri.get(), sink.Rk.get(), sink.Rv_f.get(), *sink.mat_data, M, num_threads, rhs_join_idx, rhs_agg_idx,
		    rhs_val_idx, t_chunks, "1", sink.duplicates
		);
	} else {
		BuildCSR<double>(
		    sink.Ri.get(), sink.Rk.get(), sink.Rv_d.get(), *sink.mat_data, M, num_threads, rhs_join_idx, rhs_agg_idx,
		    rhs_val_idx, t_chunks, "1", sink.duplicates
		);
	}

	t_chunks.clear();
	sink.prepare_ms[0] = ElapsedMs(prepare_begin);
	PrintStage("1-prepare-total", sink.prepare_ms[0]);

	// Reinitialize mat_data with LHS child types for the operator phase; this
	// releases the collected build-side input.
	stage_begin = SpalmClock::now();
	sink.mat_data = make_uniq<ColumnDataCollection>(sink.context_ref, sink.lhs_child_types);
	sink.mat_data->InitializeAppend(sink.append_state);
	PrintStage("1-input-deallocate", ElapsedMs(stage_begin));
	sink.collect_begin = SpalmClock::now();
	sink.finalize_ms = ElapsedMs(prepare_begin, sink.collect_begin);
	return SinkFinalizeType::READY;
}

class PhysicalSpalmOperatorState : public OperatorState {
public:
	explicit PhysicalSpalmOperatorState(ClientContext &context, const vector<LogicalType> &lhs_types)
	    : r_mat_data(context, lhs_types) {
		r_mat_data.InitializeAppend(append_state);
	}

	ColumnDataCollection r_mat_data;
	ColumnDataAppendState append_state;
};

unique_ptr<OperatorState> PhysicalSpalm::GetOperatorState(ExecutionContext &context) const {
	return make_uniq<PhysicalSpalmOperatorState>(context.client, lhs_child_types);
}

class PhysicalSpalmGlobalSourceState : public GlobalSourceState {
public:
	explicit PhysicalSpalmGlobalSourceState(const PhysicalSpalm &op)
	    : next_row(0), total_rows(0), num_threads(1), chunk_rows(200) {
		if (op.sink_state) {
			auto &sink = op.sink_state->Cast<PhysicalSpalmGlobalState>();
			num_threads = (idx_t)sink.threads;
		}
	}

	// The physical result rows are known only after the multiplication.
	void SetResultRows(idx_t rows) {
		total_rows = rows;
		chunk_rows = std::max((idx_t)1, std::min((idx_t)200, (total_rows + num_threads - 1) / num_threads));
	}
	// Sparse output: the library's blocks, claimed one at a time.
	void SetSparseBlocks(idx_t blocks) {
		sparse = true;
		total_blocks = blocks;
	}

	idx_t MaxThreads() override {
		return num_threads;
	}

	// The multiplication runs once, by the first source thread (see
	// GetDataInternal); `multiplied` is set after it finished or failed,
	// and after total_rows / chunk_rows are set.
	mutex multiply_lock;
	std::atomic<bool> multiplied {false};
	std::exception_ptr multiply_error;

	std::atomic<idx_t> next_row;
	// Source threads that started and finished; the last one to finish
	// reports the output time once.
	std::atomic<idx_t> threads_started {0};
	std::atomic<idx_t> threads_finished {0};
	std::atomic<bool> output_reported {false};
	idx_t total_rows;
	idx_t num_threads;
	idx_t chunk_rows;
	bool sparse = false;
	std::atomic<idx_t> next_block {0};
	idx_t total_blocks = 0;
};

class PhysicalSpalmLocalSourceState : public LocalSourceState {
public:
	PhysicalSpalmLocalSourceState() : row(0), row_end(0), col(0) {
	}
	// Physical result rows [row, row_end) claimed by this thread; the
	// current row continues at column col.
	idx_t row;
	idx_t row_end;
	size_t col;
	// Sparse output: the claimed block continues at its row block_row,
	// entry block_pos.
	bool in_block = false;
	idx_t block = 0;
	int block_row = 0;
	int block_pos = 0;
};

// Fills one output chunk with up to `capacity` nonzero result entries, row
// by row (no division per tuple; AVX-512 compressing stores when the CPU has
// them). Returns the number of tuples.
template <typename T>
static idx_t FillOutputChunk(const T *res, idx_t N, PhysicalSpalmGlobalSourceState &gstate,
                             PhysicalSpalmLocalSourceState &lstate, const spalm_output::DenseRowLayout &r_layout,
                             const spalm_output::DenseRowLayout &s_layout, int *out_rows, int *out_cols,
                             double *out_vals, idx_t capacity) {
	const bool simd = spalm_output::EmitRowNonzerosHasAvx512();
	const int *col_ids = s_layout.OriginalRows();
	idx_t idx = 0;
	while (idx < capacity) {
		if (lstate.row >= lstate.row_end) {
			const idx_t row_start = gstate.next_row.fetch_add(gstate.chunk_rows);
			if (row_start >= gstate.total_rows) {
				break;
			}
			lstate.row = row_start;
			lstate.row_end = std::min(row_start + gstate.chunk_rows, gstate.total_rows);
			lstate.col = 0;
		}
		idx = spalm_output::EmitRowNonzeros(res + lstate.row * N, lstate.col, N, r_layout.OriginalRow(lstate.row),
		                                    col_ids, out_rows, out_cols, out_vals, idx, capacity, simd);
		if (lstate.col == N) {
			lstate.row++;
			lstate.col = 0;
		}
	}
	return idx;
}

// Sparse output: the same tuples from the library's row blocks (only entries
// that are not 0, as FillOutputChunk), one block claimed at a time.
template <typename T>
static idx_t FillSparseOutputChunk(const spalm_output::SparseResult &result, PhysicalSpalmGlobalSourceState &gstate,
                                   PhysicalSpalmLocalSourceState &lstate, const spalm_output::DenseRowLayout &r_layout,
                                   const spalm_output::DenseRowLayout &s_layout, int *out_rows, int *out_cols,
                                   double *out_vals, idx_t capacity) {
	const int *row_ids = r_layout.OriginalRows();
	const int *col_ids = s_layout.OriginalRows();
	idx_t idx = 0;
	while (idx < capacity) {
		if (!lstate.in_block) {
			const idx_t b = gstate.next_block.fetch_add(1);
			if (b >= gstate.total_blocks) {
				break;
			}
			const auto &claimed = result.Blocks()[b];
			if (claimed.rows <= 0) {
				continue;
			}
			lstate.block = b;
			lstate.block_row = 0;
			lstate.block_pos = claimed.starts[0];
			lstate.in_block = true;
		}
		const auto &block = result.Blocks()[lstate.block];
		idx = spalm_output::EmitBlockNonzeros<T>(block, lstate.block_row, lstate.block_pos, row_ids, col_ids, out_rows,
		                                         out_cols, out_vals, idx, capacity);
		if (lstate.block_row >= block.rows) {
			lstate.in_block = false;
		}
	}
	return idx;
}

OperatorResultType PhysicalSpalm::Execute(
    ExecutionContext &context, DataChunk &input, DataChunk &chunk, GlobalOperatorState &gstate_p, OperatorState &state_p
) const {
	auto &op_state = state_p.Cast<PhysicalSpalmOperatorState>();
	op_state.r_mat_data.Append(op_state.append_state, input);
	return OperatorResultType::NEED_MORE_INPUT;
}

OperatorFinalizeResultType PhysicalSpalm::FinalExecute(
    ExecutionContext &context, DataChunk &output, GlobalOperatorState &gstate_p, OperatorState &state_p
) const {
	auto &sink = sink_state->Cast<PhysicalSpalmGlobalState>();
	auto &op_state = state_p.Cast<PhysicalSpalmOperatorState>();
	// Only merge this thread's probe-side input; the multiplication runs in
	// the output phase, after every probe-side thread has been merged. It used
	// to run in the FinalExecute that counted as many arrivals as operator
	// states had been created so far. A thread that created its state after
	// the others had finished was not counted: the multiplication started
	// without its input, which was then dropped (e.g. one row group of S).
	lock_guard<mutex> guard(sink.lock);
	const auto combine_begin = SpalmClock::now();
	sink.mat_data->Combine(op_state.r_mat_data);
	sink.combine_ms[1] += ElapsedMs(combine_begin);
	output.SetCardinality(0);
	return OperatorFinalizeResultType::FINISHED;
}

// Builds S's CSR and the result buffer, then calls the native library. Runs
// once, at the start of the output phase.
void PhysicalSpalm::Multiply(ClientContext &context) const {
	auto &sink = sink_state->Cast<PhysicalSpalmGlobalState>();
	const auto prepare_begin = SpalmClock::now();
	sink.multiply_begin = prepare_begin;
	// Scanning the probe side and merging it, until the output phase starts.
	PrintStage("2-collect-input", ElapsedMs(sink.collect_begin, prepare_begin));
	PrintStage("2-combine-input", sink.combine_ms[1]);
	const int num_threads = sink.threads;
	omp_set_num_threads(num_threads);

	// Derive operator-side dimensions from collected data
	const int op_nnz = CheckedEntryCount(*sink.mat_data);
	auto stage_begin = SpalmClock::now();
	const auto s_max = ScanInputMax(
	    *sink.mat_data, num_threads, sink.lhs_agg_idx, sink.lhs_join_idx, sink.lhs_val_idx, sink.use_float
	);
	PrintStage("2-dimension-scan", ElapsedMs(stage_begin));

	const int N = s_max.max_row + 1; // 0 when no entry participates
	// K is the bigger of the two max join column values (+1)
	const int K = std::max(sink.sink_max_join, s_max.max_key) + 1;
	sink.N = N;
	sink.K = K;
	printf("[SPALM FinalExecute] derived N=%d, K=%d, op_nnz=%d\n", N, K, op_nnz);
	// Allocate operator CSR arrays (same initialization as the sink side).
	stage_begin = SpalmClock::now();
	sink.Sj = make_uniq_array_uninitialized<int>(N + 1);
	sink.Sk = make_uniq_array_uninitialized<int>(op_nnz);
	if (sink.use_float) {
		sink.Sv_f = make_uniq_array_uninitialized<float>(op_nnz);
	} else {
		sink.Sv_d = make_uniq_array_uninitialized<double>(op_nnz);
	}
	PrintStage("2-csr-allocate", ElapsedMs(stage_begin));

	stage_begin = SpalmClock::now();
	std::vector<DataChunk> t_chunks(num_threads);
	for (auto &chunk : t_chunks) {
		sink.mat_data->InitializeScanChunk(chunk);
	}
	PrintStage("2-scan-chunks-prepare", ElapsedMs(stage_begin));

	if (sink.use_float) {
		BuildCSR<float>(
		    sink.Sj.get(), sink.Sk.get(), sink.Sv_f.get(), *sink.mat_data, N, num_threads, lhs_join_idx, lhs_agg_idx,
		    lhs_val_idx, t_chunks, "2", sink.duplicates
		);
	} else {
		BuildCSR<double>(
		    sink.Sj.get(), sink.Sk.get(), sink.Sv_d.get(), *sink.mat_data, N, num_threads, lhs_join_idx, lhs_agg_idx,
		    lhs_val_idx, t_chunks, "2", sink.duplicates
		);
	}

	const auto conf = ReadSpalmConf(context);
	// Loaded before the result is allocated: whether the result must be
	// zeroed depends on it. Kept out of the preparation time, as before.
	stage_begin = SpalmClock::now();
	const SpalmLibrary library = LoadSpalmLibrary(ResolveSpalmLibrary(context, conf));
	const double load_ms = ElapsedMs(stage_begin);
	PrintStage("library-load", load_ms);
	// init_method sparse_sparse_output / FORCE_MKL_SPARSE_SPARSE_OUTPUT: the
	// library runs sparse / FORCE_MKL_SPARSE through spalm_sparse() and
	// returns row blocks; no dense result is allocated.
	// no_fallback_sparse_output: no_fallback through spalm_sparse_or_dense();
	// the dense result is allocated (as for no_fallback) only if the library
	// asks for it, from inside the call. Every other init_method is
	// unchanged. The base method is what the library and the placement
	// choices below see.
	// SET spalm_methods can choose the method of this operator; the others
	// use init_method of spalm.conf.
	auto init_method_entry = conf.values.find("init_method");
	const std::string requested_method =
	    method_choice.forced ? method_choice.method
		                     : (init_method_entry != conf.values.end() ? init_method_entry->second : "");
	sink.requested_method = requested_method;
	const auto method = spalm_output::ResolveSpalmMethod(requested_method);
	const std::string &init_method = method.init_method;
	sink.sparse_output = method.sparse_output;
	if (sink.sparse_output && !library.spalm_sparse) {
		throw InvalidInputException("spalm: init_method %s needs a SPALM library with sparse output (spalm_sparse, "
		                            "result ABI %d)",
		                            requested_method, spalm_output::kSparseResultAbi);
	}
	if (method.dense_on_request && !library.spalm_sparse_or_dense) {
		throw InvalidInputException("spalm: init_method %s needs a SPALM library with spalm_sparse_or_dense "
		                            "(inner-v29 or later)",
		                            requested_method);
	}
	printf("[result-format] %s init_method=%s base=%s\n", sink.sparse_output ? "sparse" : "dense",
	       requested_method.c_str(), init_method.c_str());
	auto compact_rows_entry = conf.values.find("result_compact_rows");
	const bool compact_rows = compact_rows_entry == conf.values.end() || compact_rows_entry->second != "0";
	auto parallel_zero_entry = conf.values.find("result_parallel_zero");
	const bool parallel_zero = parallel_zero_entry == conf.values.end() || parallel_zero_entry->second != "0";
	auto huge_pages_entry = conf.values.find("result_huge_pages");
	const bool huge_pages = huge_pages_entry == conf.values.end() || huge_pages_entry->second != "0";
	// Where the huge-page result starts. Its rows are physical_N values apart
	// (16000 doubles: a multiple of 64 bytes). In encoder-1025 (outer-v5)
	// DD ran 4-8% faster with cache-line aligned rows (offset 0), while SS
	// and MKL sparse ran 7-21% slower unless the rows start 16 bytes past a
	// cache line, as with malloc's placement in outer-v4. So SS keeps that
	// placement, and so do the MKL baselines (MKL sparse and MKL dense): they
	// run on the result as an ordinary malloc'd buffer would place it, not
	// at a position chosen for SPALM. DD, SD, DS and automatic dispatch get
	// cache-line aligned rows. result_base_offset overrides.
	const bool malloc_placement =
	    init_method == "sparse" || init_method == "FORCE_MKL_SPARSE" || init_method == "FORCE_MKL_DENSE";
	size_t base_offset = malloc_placement ? 16 : 0;
	// The result is a fresh anonymous mapping, which reads as zeros
	// (result_fresh_mapping = 0 restores the outer-v17 allocation). For
	// SPALM's methods it is pre-faulted by the query's threads with
	// MADV_POPULATE_WRITE (result_prefault = memset zeroes it instead, the
	// outer-v17 pass): their scattered first writes cost much more inside the
	// kernels (outer-v18). The forced MKL backends write the whole result
	// block by block (GEMM with beta = 0, mkl_sparse_?_spmmd), so they first-
	// touch it themselves, which cost them no more than the pre-fault pass in
	// outer-v17. Without a fresh mapping, SPALM's methods are zeroed and the
	// MKL backends get the result unzeroed when the library accepts that.
	// result_mkl_skip_zero = 0 prepares the MKL result like SPALM's.
	auto fresh_mapping_entry = conf.values.find("result_fresh_mapping");
	const bool fresh_mapping = fresh_mapping_entry == conf.values.end() || fresh_mapping_entry->second != "0";
	auto prefault_entry = conf.values.find("result_prefault");
	const bool populate = prefault_entry == conf.values.end() || prefault_entry->second != "memset";
	auto mkl_skip_zero_entry = conf.values.find("result_mkl_skip_zero");
	const bool forced_mkl = init_method == "FORCE_MKL_DENSE" || init_method == "FORCE_MKL_SPARSE";
	const bool mkl_first_touch =
	    forced_mkl && (mkl_skip_zero_entry == conf.values.end() || mkl_skip_zero_entry->second != "0");
	const bool mkl_unzeroed = mkl_first_touch && library.accepts_unzeroed_result;
	// Whether the result handed to the library holds zeros (result_zeroed).
	bool result_zeroed = true;
	auto base_offset_entry = conf.values.find("result_base_offset");
	if (base_offset_entry != conf.values.end()) {
		base_offset = (size_t)std::stoull(base_offset_entry->second);
	}

	// Drop structurally empty rows of R and S (rows without a stored entry):
	// compact row-pointer views over the same entry arrays, so K, entry
	// offsets and order stay intact. The result is physical_M x physical_N;
	// output restores the original IDs.
	stage_begin = SpalmClock::now();
	sink.s_layout.Initialize(sink.Sj.get(), N, 0, compact_rows);
	sink.r_layout.Initialize(sink.Ri.get(), sink.M, sink.s_layout.Rows(), compact_rows);
	const int physical_M = sink.r_layout.Rows();
	const int physical_N = sink.s_layout.Rows();
	PrintStage("result-layout-prepare", ElapsedMs(stage_begin));
	printf(
	    "[result-layout] logical_M=%d physical_M=%d logical_N=%d physical_N=%d compact_rows=%d bytes=%llu\n", sink.M,
	    physical_M, N, physical_N, int(compact_rows),
	    (unsigned long long)(sink.use_float ? sink.r_layout.Bytes<float>() : sink.r_layout.Bytes<double>())
	);
	// Same limit as the native library (its kernels use 32-bit result
	// offsets), checked before allocating the dense result.
	if (physical_M > 0 && physical_N > 0 && (long long)(physical_M + 16) * (physical_N + 32) > INT_MAX) {
		throw InvalidInputException(
		    "SPALM result of %d x %d is too large for 32-bit result offsets", physical_M, physical_N
		);
	}

	// Allocate result array (physical_M x physical_N). make_uniq_array would
	// zero it on one thread (new T[n]()), page faults included; allocate a
	// fresh zero-filled mapping (on 2 MiB huge pages unless
	// result_huge_pages = 0) and pre-fault it once with the query's threads,
	// spreading the first touch. Otherwise it is allocated uninitialized and
	// zeroed once with the query's threads. Sparse output: none, except for
	// no_fallback_sparse_output when the library asks for it (then from
	// inside the library call, so library-call-total includes these stages).
	auto allocate_dense_result = [&]() {
		const auto alloc_begin = SpalmClock::now();
		const idx_t result_size = sink.r_layout.Elements();
		bool advised = false, zeroed = false;
		if (sink.use_float) {
			sink.result_f = spalm_output::AllocateDenseResult<float>(result_size, huge_pages, base_offset, advised,
			                                                         zeroed, fresh_mapping);
		} else {
			sink.result_d = spalm_output::AllocateDenseResult<double>(result_size, huge_pages, base_offset, advised,
			                                                          zeroed, fresh_mapping);
		}
		const auto zero_begin = SpalmClock::now();
		PrintStage("result-allocate", ElapsedMs(alloc_begin, zero_begin));
		printf("[result-huge-pages] requested=%d advised=%d base_offset=%zu fresh_mapping=%d\n", int(huge_pages),
		       int(advised), advised || zeroed ? base_offset : (size_t)0, int(zeroed));
		const char *zero_method = "memset";
		bool populated = false;
		if (zeroed && populate && !mkl_first_touch) {
			populated = sink.use_float
			                ? spalm_output::PrefaultDenseResult(sink.result_f.get(), result_size, num_threads, advised)
			                : spalm_output::PrefaultDenseResult(sink.result_d.get(), result_size, num_threads, advised);
		}
		if (zeroed && mkl_first_touch) {
			// Zero-filled; MKL first-touches it while writing it.
			zero_method = "none";
		} else if (populated) {
			zero_method = "populate";
		} else if (!zeroed && mkl_unzeroed) {
			// The library writes every element (result_zeroed = 0).
			zero_method = "skipped";
			result_zeroed = false;
		} else if (sink.use_float) {
			spalm_output::ZeroDenseResult(sink.result_f.get(), result_size, num_threads, parallel_zero);
		} else {
			spalm_output::ZeroDenseResult(sink.result_d.get(), result_size, num_threads, parallel_zero);
		}
		printf("[result-zero-policy] parallel_requested=%d threads=%d method=%s\n", int(parallel_zero), num_threads,
		       zero_method);
		const auto zero_end = SpalmClock::now();
		PrintStage("result-zero", ElapsedMs(zero_begin, zero_end));
		PrintStage("result-allocate-zero-total", ElapsedMs(alloc_begin, zero_end));
	};
	if (!sink.sparse_output) {
		allocate_dense_result();
	} else if (!method.dense_on_request) {
		PrintStage("result-allocate-zero-total", 0.0);
	}

	t_chunks.clear();
	sink.prepare_ms[1] = ElapsedMs(prepare_begin) - load_ms;
	PrintStage("2-prepare-total", sink.prepare_ms[1]);

	// Failures throw instead of returning an empty result without an error.
	const spalm_fn_t spalm_fn = library.spalm;

	stage_begin = SpalmClock::now();
	std::vector<std::string> kv_keys, kv_vals;
	std::string threads_str = std::to_string(sink.threads);
	kv_keys.push_back("threads");
	kv_vals.push_back(threads_str);
	// Ahead of the configuration's keys, so a stray result_zeroed there
	// cannot claim a zeroed result that is not (the library takes the first).
	kv_keys.push_back("result_zeroed");
	kv_vals.push_back(result_zeroed ? "1" : "0");
	// The method resolved above, which may not be the one of spalm.conf
	if (!init_method.empty()) {
		kv_keys.push_back("init_method");
		kv_vals.push_back(init_method);
	}
	for (auto &kv : conf.values) {
		if (kv.first == "so_dir" || kv.first == "init_method")
			continue;
		kv_keys.push_back(kv.first);
		kv_vals.push_back(kv.second);
	}
	std::vector<const char *> c_keys, c_vals;
	for (size_t i = 0; i < kv_keys.size(); i++) {
		c_keys.push_back(kv_keys[i].c_str());
		c_vals.push_back(kv_vals[i].c_str());
	}

	int spalm_type = sink.use_float ? 0 : 1;
	void *rv_ptr = sink.use_float ? (void *)sink.Rv_f.get() : (void *)sink.Rv_d.get();
	void *sv_ptr = sink.use_float ? (void *)sink.Sv_f.get() : (void *)sink.Sv_d.get();
	void *result_ptr = sink.use_float ? (void *)sink.result_f.get() : (void *)sink.result_d.get();
	const double config_ms = ElapsedMs(stage_begin);
	PrintStage("library-config-setup", config_ms);
	// Wrapper work before the native call: both CSR builds, the
	// result buffer, library lookup and options.
	PrintStage("prepare-total", sink.prepare_ms[0] + sink.prepare_ms[1] + load_ms + config_ms);

	stage_begin = SpalmClock::now();
	int status;
	if (sink.sparse_output && method.dense_on_request) {
		// The keys say result_zeroed = 1: the allocation zero-fills (no_fallback
		// is not a forced MKL method, the only case that skips zeroing).
		DenseResultRequest request;
		request.allocate = [&]() -> void * {
			allocate_dense_result();
			if (!result_zeroed) {
				throw InternalException("spalm: the requested dense result was not zeroed");
			}
			return sink.use_float ? (void *)sink.result_f.get() : (void *)sink.result_d.get();
		};
		void *handle = nullptr;
		status = library.spalm_sparse_or_dense(
		    spalm_type, sink.r_layout.RowPointers(sink.Ri.get()), sink.Rk.get(), rv_ptr,
		    sink.s_layout.RowPointers(sink.Sj.get()), sink.Sk.get(), sv_ptr, sink.r_layout.Rows(), sink.K,
		    sink.s_layout.Rows(), (int)c_keys.size(), c_keys.data(), c_vals.data(), ProvideDenseResult, &request, &handle);
		sink.native_end = SpalmClock::now();
		sink.sparse_result.Reset(handle, library.sparse_free);
		if (request.error) {
			std::rethrow_exception(request.error);
		}
		if (status == 0 && request.called) {
			sink.sparse_output = false;
			printf("[result-format-final] dense\n");
		} else if (status == 0) {
			PrintStage("result-allocate-zero-total", 0.0);
			long long blocks = 0;
			const auto *first = library.sparse_blocks(handle, &blocks);
			sink.sparse_result.SetBlocks(first, (size_t)std::max(0LL, blocks));
			printf("[result-format-final] sparse\n");
			printf("[result-sparse] blocks=%lld\n", blocks);
		}
	} else if (sink.sparse_output) {
		void *handle = nullptr;
		status = library.spalm_sparse(spalm_type, sink.r_layout.RowPointers(sink.Ri.get()), sink.Rk.get(), rv_ptr,
		                              sink.s_layout.RowPointers(sink.Sj.get()), sink.Sk.get(), sv_ptr,
		                              sink.r_layout.Rows(), sink.K, sink.s_layout.Rows(), (int)c_keys.size(),
		                              c_keys.data(), c_vals.data(), &handle);
		sink.native_end = SpalmClock::now();
		sink.sparse_result.Reset(handle, library.sparse_free);
		if (status == 0) {
			long long blocks = 0;
			const auto *first = library.sparse_blocks(handle, &blocks);
			sink.sparse_result.SetBlocks(first, (size_t)std::max(0LL, blocks));
			printf("[result-sparse] blocks=%lld\n", blocks);
		}
	} else {
		status = spalm_fn(spalm_type, sink.r_layout.RowPointers(sink.Ri.get()), sink.Rk.get(), rv_ptr,
		                  sink.s_layout.RowPointers(sink.Sj.get()), sink.Sk.get(), sv_ptr, sink.r_layout.Rows(), sink.K,
		                  sink.s_layout.Rows(), false, result_ptr, nullptr, nullptr, nullptr, (int)c_keys.size(),
		                  c_keys.data(), c_vals.data());
		sink.native_end = SpalmClock::now();
	}
	PrintStage("library-call-total", ElapsedMs(stage_begin, sink.native_end));
	if (status != 0) {
		// 1 invalid argument, 2 parameter files, 3 MKL baseline, 4 internal.
		throw InvalidInputException(
		    "spalm: native multiplication failed with status %d (see stderr for details)", status
		);
	}
}

//===--------------------------------------------------------------------===//
// Source Interface
//===--------------------------------------------------------------------===//
unique_ptr<GlobalSourceState> PhysicalSpalm::GetGlobalSourceState(ClientContext &context) const {
	return make_uniq<PhysicalSpalmGlobalSourceState>(*this);
}

unique_ptr<LocalSourceState>
PhysicalSpalm::GetLocalSourceState(ExecutionContext &context, GlobalSourceState &gstate) const {
	gstate.Cast<PhysicalSpalmGlobalSourceState>().threads_started++;
	return make_uniq<PhysicalSpalmLocalSourceState>();
}

SourceResultType
PhysicalSpalm::GetDataInternal(ExecutionContext &context, DataChunk &output, OperatorSourceInput &input) const {
	auto &sink = sink_state->Cast<PhysicalSpalmGlobalState>();
	auto &gstate = input.global_state.Cast<PhysicalSpalmGlobalSourceState>();
	auto &lstate = input.local_state.Cast<PhysicalSpalmLocalSourceState>();

	// This source pipeline is scheduled only after the probe pipeline has
	// finished, i.e. after every probe-side FinalExecute, so the collected
	// input is complete. The first source thread multiplies; others wait.
	if (!gstate.multiplied.load(std::memory_order_acquire)) {
		lock_guard<mutex> guard(gstate.multiply_lock);
		if (!gstate.multiplied.load(std::memory_order_relaxed)) {
			try {
				Multiply(context.client);
				if (sink.sparse_output) {
					gstate.SetSparseBlocks((idx_t)sink.sparse_result.Count());
				} else {
					gstate.SetResultRows((idx_t)sink.r_layout.Rows());
				}
			} catch (...) {
				gstate.multiply_error = std::current_exception();
			}
			gstate.multiplied.store(true, std::memory_order_release);
		}
	}
	if (gstate.multiply_error) {
		std::rethrow_exception(gstate.multiply_error);
	}

	const idx_t N = (idx_t)sink.s_layout.Rows();
	const idx_t total_rows = gstate.total_rows; // physical M
	const idx_t vec_size = 2048;

	output.SetCapacity(vec_size);
	// Use dynamic output indices: rhs_output_idx for M dimension (ai), lhs_output_idx for N dimension (bj)
	int *out_m_dim = (int *)output.data[rhs_output_idx].GetData(); // ai
	int *out_n_dim = (int *)output.data[lhs_output_idx].GetData(); // bj
	// SUM returns DOUBLE, so the output column is DOUBLE for float inputs too.
	double *out_val = (double *)output.data[2].GetData();
	idx_t idx;
	if (gstate.sparse) {
		idx = sink.use_float ? FillSparseOutputChunk<float>(sink.sparse_result, gstate, lstate, sink.r_layout,
		                                                    sink.s_layout, out_m_dim, out_n_dim, out_val, vec_size)
		                     : FillSparseOutputChunk<double>(sink.sparse_result, gstate, lstate, sink.r_layout,
		                                                     sink.s_layout, out_m_dim, out_n_dim, out_val, vec_size);
	} else {
		idx = sink.use_float ? FillOutputChunk(sink.result_f.get(), N, gstate, lstate, sink.r_layout, sink.s_layout,
		                                       out_m_dim, out_n_dim, out_val, vec_size)
		                     : FillOutputChunk(sink.result_d.get(), N, gstate, lstate, sink.r_layout, sink.s_layout,
		                                       out_m_dim, out_n_dim, out_val, vec_size);
	}

	output.SetCardinality(idx);

	const bool all_done = gstate.sparse
	                          ? gstate.next_block.load() >= gstate.total_blocks && !lstate.in_block
	                          : (gstate.next_row.load() >= total_rows) && (lstate.row >= lstate.row_end);
	if (all_done) {
		// The old check against MaxThreads() never fired when DuckDB ran
		// fewer source threads.
		if (++gstate.threads_finished == gstate.threads_started.load() && !gstate.output_reported.exchange(true)) {
			const double output_ms = ElapsedMs(sink.native_end);
			PrintStage("output-total", output_ms);
			// One line per operator with its own wall time, which other lines of
			// operators that run at the same time cannot split: the first input
			// (Finalize), the second and the native call (Multiply), the output.
			const double multiply_ms = ElapsedMs(sink.multiply_begin, sink.native_end);
			printf(
			    "[spalm-operator] relations=%s method=%s source=%s finalize_ms=%.6f multiply_ms=%.6f "
			    "output_ms=%.6f total_ms=%.6f\n",
			    method_choice.relations.c_str(), sink.requested_method.empty() ? "auto" : sink.requested_method.c_str(),
			    method_choice.forced ? "spalm_methods" : "spalm.conf", sink.finalize_ms, multiply_ms, output_ms,
			    sink.finalize_ms + multiply_ms + output_ms
			);
			fflush(stdout);
		}
		return SourceResultType::FINISHED;
	}
	return SourceResultType::HAVE_MORE_OUTPUT;
}

//===--------------------------------------------------------------------===//
// Pipeline Construction
//===--------------------------------------------------------------------===//
void PhysicalSpalm::BuildPipelines(Pipeline &current, MetaPipeline &meta_pipeline) {
	PhysicalJoin::BuildJoinPipelines(current, meta_pipeline, *this);
}

vector<const_reference<PhysicalOperator>> PhysicalSpalm::GetSources() const {
	return {*this};
}
} // namespace duckdb
