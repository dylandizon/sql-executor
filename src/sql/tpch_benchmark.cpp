#include "vec/sql/tpch_benchmark.hpp"

#include <chrono>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <variant>

namespace vec::sql {

namespace {

std::string FormatCell(const vector::ScalarValue& val) {
    if (std::holds_alternative<std::monostate>(val)) return "NULL";
    if (const auto* p = std::get_if<int64_t>(&val)) return std::to_string(*p);
    if (const auto* p = std::get_if<double>(&val)) {
        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2) << *p;
        return oss.str();
    }
    if (const auto* p = std::get_if<bool>(&val)) return *p ? "true" : "false";
    if (const auto* p = std::get_if<vector::StringView>(&val)) return p->ToString();
    return "?";
}

bool ValidateFinite(const exec::QueryResult& res) {
    for (size_t r = 0; r < res.TotalRows(); ++r) {
        for (size_t c = 0; c < res.column_types.size(); ++c) {
            const auto& v = res.GetValue(r, c);
            if (const auto* d = std::get_if<double>(&v)) {
                if (!std::isfinite(*d)) return false;
            }
        }
    }
    return true;
}

bool ResultsMatch(const exec::QueryResult& a, const exec::QueryResult& b) {
    if (a.TotalRows() != b.TotalRows() || a.column_types.size() != b.column_types.size()) {
        return false;
    }
    for (size_t r = 0; r < a.TotalRows(); ++r) {
        for (size_t c = 0; c < a.column_types.size(); ++c) {
            const auto& va = a.GetValue(r, c);
            const auto& vb = b.GetValue(r, c);
            if (va.index() != vb.index()) return false;
            if (const auto* da = std::get_if<double>(&va)) {
                const double db = std::get<double>(vb);
                if (std::isnan(*da) && std::isnan(db)) continue;
                if (std::abs(*da - db) > 1e-6 * std::max(1.0, std::abs(*da))) return false;
            } else if (const auto* ia = std::get_if<int64_t>(&va)) {
                if (*ia != std::get<int64_t>(vb)) return false;
            } else if (const auto* ba = std::get_if<bool>(&va)) {
                if (*ba != std::get<bool>(vb)) return false;
            } else if (const auto* sa = std::get_if<vector::StringView>(&va)) {
                if (sa->ToString() != std::get<vector::StringView>(vb).ToString()) return false;
            }
        }
    }
    return true;
}

}  // namespace

const std::vector<TpchQuerySpec>& GetTpchQueries() {
    static const std::vector<TpchQuerySpec> kQueries = {
        {"Q1",
         "SELECT l_returnflag, l_linestatus, "
         "SUM(l_quantity) AS sum_qty, "
         "SUM(l_extendedprice) AS sum_base_price, "
         "SUM(l_extendedprice * (1 - l_discount)) AS sum_disc_price, "
         "SUM(l_extendedprice * (1 - l_discount) * (1 + l_tax)) AS sum_charge, "
         "AVG(l_quantity) AS avg_qty, "
         "AVG(l_extendedprice) AS avg_price, "
         "AVG(l_discount) AS avg_disc, "
         "COUNT(*) AS count_order "
         "FROM lineitem "
         "WHERE l_shipdate <= DATE '1998-12-01' - INTERVAL '90' DAY "
         "GROUP BY l_returnflag, l_linestatus "
         "ORDER BY l_returnflag, l_linestatus;"},
        {"Q3",
         "SELECT l_orderkey, SUM(l_extendedprice * (1 - l_discount)) AS revenue, "
         "o_orderdate, o_shippriority "
         "FROM customer, orders, lineitem "
         "WHERE c_mktsegment = 'BUILDING' "
         "AND c_custkey = o_custkey "
         "AND l_orderkey = o_orderkey "
         "AND o_orderdate < DATE '1995-03-15' "
         "AND l_shipdate > DATE '1995-03-15' "
         "GROUP BY l_orderkey, o_orderdate, o_shippriority "
         "ORDER BY revenue DESC, o_orderdate ASC "
         "LIMIT 10;"},
        {"Q5",
         "SELECT n_name, SUM(l_extendedprice * (1 - l_discount)) AS revenue "
         "FROM customer, orders, lineitem, supplier, nation, region "
         "WHERE c_custkey = o_custkey "
         "AND l_orderkey = o_orderkey "
         "AND l_suppkey = s_suppkey "
         "AND c_nationkey = s_nationkey "
         "AND s_nationkey = n_nationkey "
         "AND n_regionkey = r_regionkey "
         "AND r_name = 'ASIA' "
         "AND o_orderdate >= DATE '1995-01-01' "
         "AND o_orderdate < DATE '1995-01-01' + INTERVAL '1' YEAR "
         "GROUP BY n_name "
         "ORDER BY revenue DESC;"},
        {"Q6",
         "SELECT SUM(l_extendedprice * l_discount) AS revenue "
         "FROM lineitem "
         "WHERE l_shipdate >= DATE '1994-01-01' "
         "AND l_shipdate < DATE '1994-01-01' + INTERVAL '1' YEAR "
         "AND l_discount BETWEEN 0.06 - 0.01 AND 0.06 + 0.01 "
         "AND l_quantity < 24;"},
        {"Q9",
         "SELECT nation, o_year, SUM(amount) AS sum_profit "
         "FROM ("
         "SELECT n_name AS nation, EXTRACT(YEAR FROM o_orderdate) AS o_year, "
         "l_extendedprice * (1 - l_discount) - ps_supplycost * l_quantity AS amount "
         "FROM part, supplier, lineitem, partsupp, orders, nation "
         "WHERE s_suppkey = l_suppkey AND ps_suppkey = l_suppkey AND ps_partkey = l_partkey "
         "AND p_partkey = l_partkey AND o_orderkey = l_orderkey AND s_nationkey = n_nationkey "
         "AND p_name LIKE '%green%'"
         ") AS profit "
         "GROUP BY nation, o_year "
         "ORDER BY nation, o_year DESC;"},
        {"Q10",
         "SELECT c_custkey, c_name, SUM(l_extendedprice * (1 - l_discount)) AS revenue, "
         "c_acctbal, n_name, c_address, c_phone, c_comment "
         "FROM customer, orders, lineitem, nation "
         "WHERE c_custkey = o_custkey "
         "AND l_orderkey = o_orderkey "
         "AND o_orderdate >= DATE '1993-10-01' "
         "AND o_orderdate < DATE '1993-10-01' + INTERVAL '3' MONTH "
         "AND l_returnflag = 'R' "
         "AND c_nationkey = n_nationkey "
         "GROUP BY c_custkey, c_name, c_acctbal, c_phone, n_name, c_address, c_comment "
         "ORDER BY revenue DESC "
         "LIMIT 20;"},
        {"Q12",
         "SELECT l_shipmode, "
         "SUM(CASE WHEN o_orderpriority = '1-URGENT' OR o_orderpriority = '2-HIGH' THEN 1 ELSE 0 END) AS high_line_count, "
         "SUM(CASE WHEN o_orderpriority <> '1-URGENT' AND o_orderpriority <> '2-HIGH' THEN 1 ELSE 0 END) AS low_line_count "
         "FROM orders, lineitem "
         "WHERE o_orderkey = l_orderkey "
         "AND l_shipmode IN ('MAIL', 'SHIP') "
         "AND l_commitdate < l_receiptdate "
         "AND l_shipdate < l_commitdate "
         "AND l_receiptdate >= DATE '1994-01-01' "
         "AND l_receiptdate < DATE '1994-01-01' + INTERVAL '1' YEAR "
         "GROUP BY l_shipmode "
         "ORDER BY l_shipmode;"},
        {"Q14",
         "SELECT 100.00 * SUM(CASE WHEN p_type LIKE 'PROMO%' "
         "THEN l_extendedprice * (1 - l_discount) ELSE 0 END) "
         "/ SUM(l_extendedprice * (1 - l_discount)) AS promo_revenue "
         "FROM lineitem, part "
         "WHERE l_partkey = p_partkey "
         "AND l_shipdate >= DATE '1995-09-01' "
         "AND l_shipdate < DATE '1995-09-01' + INTERVAL '1' MONTH;"},
        {"Q18",
         "SELECT c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice, SUM(l_quantity) AS sum_qty "
         "FROM customer, orders, lineitem "
         "WHERE o_orderkey IN (SELECT l_orderkey FROM lineitem GROUP BY l_orderkey HAVING SUM(l_quantity) > 300) "
         "AND c_custkey = o_custkey "
         "AND o_orderkey = l_orderkey "
         "GROUP BY c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice "
         "ORDER BY o_totalprice DESC, o_orderdate "
         "LIMIT 100;"},
        {"Q19",
         "SELECT SUM(l_extendedprice * (1 - l_discount)) AS revenue "
         "FROM lineitem, part "
         "WHERE (p_partkey = l_partkey AND p_brand = 'Brand#12' "
         "AND p_container IN ('SM CASE', 'SM BOX', 'SM PACK', 'SM PKG') "
         "AND l_quantity >= 1 AND l_quantity <= 1 + 10 "
         "AND p_size BETWEEN 1 AND 5 "
         "AND l_shipmode IN ('AIR', 'AIR REG') "
         "AND l_shipinstruct = 'DELIVER IN PERSON') "
         "OR (p_partkey = l_partkey AND p_brand = 'Brand#23' "
         "AND p_container IN ('MED BAG', 'MED BOX', 'MED PKG', 'MED PACK') "
         "AND l_quantity >= 10 AND l_quantity <= 10 + 10 "
         "AND p_size BETWEEN 1 AND 10 "
         "AND l_shipmode IN ('AIR', 'AIR REG') "
         "AND l_shipinstruct = 'DELIVER IN PERSON') "
         "OR (p_partkey = l_partkey AND p_brand = 'Brand#34' "
         "AND p_container IN ('LG CASE', 'LG BOX', 'LG PACK', 'LG PKG') "
         "AND l_quantity >= 20 AND l_quantity <= 20 + 10 "
         "AND p_size BETWEEN 1 AND 15 "
         "AND l_shipmode IN ('AIR', 'AIR REG') "
         "AND l_shipinstruct = 'DELIVER IN PERSON');"},
    };
    return kQueries;
}

std::vector<TpchBenchmarkRow> RunTpchBenchmark(const QueryEngine& engine, bool validate_replay) {
    std::vector<TpchBenchmarkRow> rows;
    const auto& queries = GetTpchQueries();
    rows.reserve(queries.size());

    for (const auto& q : queries) {
        TpchBenchmarkRow row;
        row.name = q.name;
        try {
            const auto t0 = std::chrono::steady_clock::now();
            auto res = engine.ExecuteSql(q.sql);
            const auto t1 = std::chrono::steady_clock::now();
            row.elapsed_ms =
                std::chrono::duration<double, std::milli>(t1 - t0).count();
            row.row_count = res.result.TotalRows();

            if (!ValidateFinite(res.result)) {
                row.ok = false;
                row.status_detail = "non-finite output";
            } else if (validate_replay) {
                const auto plan_json = engine.DumpPlanJson(q.sql);
                const auto replayed = engine.ExecutePlanJson(plan_json);
                if (!ResultsMatch(res.result, replayed.result)) {
                    row.ok = false;
                    row.status_detail = "replay mismatch";
                } else {
                    row.ok = true;
                    row.status_detail = "validated";
                }
            } else {
                row.ok = true;
                row.status_detail = "validated";
            }

            if (row.row_count > 0 && !res.result.column_types.empty()) {
                row.sample_value = FormatCell(res.result.GetValue(0, 0));
                if (res.result.column_types.size() > 1) {
                    row.sample_value += ", " + FormatCell(res.result.GetValue(0, 1));
                }
            } else {
                row.sample_value = "(empty)";
            }
        } catch (const std::exception& ex) {
            row.ok = false;
            row.status_detail = ex.what();
        }
        rows.push_back(std::move(row));
    }

    return rows;
}

std::string FormatTpchBenchmarkTable(const std::vector<TpchBenchmarkRow>& rows) {
    std::ostringstream oss;
    oss << std::left << std::setw(8) << "Query" << std::setw(8) << "Status"
        << std::right << std::setw(8) << "Rows" << std::setw(12) << "Time (ms)"
        << "  " << std::left << std::setw(22) << "Sample (row 0)" << "Detail\n";
    oss << std::string(72, '-') << "\n";

    double total_ms = 0.0;
    size_t passed = 0;
    for (const auto& r : rows) {
        total_ms += r.elapsed_ms;
        if (r.ok) ++passed;
        oss << std::left << std::setw(8) << r.name << std::setw(8) << (r.ok ? "PASS" : "FAIL")
            << std::right << std::setw(8) << r.row_count << std::setw(12) << std::fixed
            << std::setprecision(2) << r.elapsed_ms << "  " << std::left << std::setw(22)
            << r.sample_value << r.status_detail << "\n";
    }
    oss << std::string(72, '-') << "\n";
    oss << "Summary: " << passed << "/" << rows.size() << " queries passed, total time = "
        << std::fixed << std::setprecision(2) << total_ms << " ms\n";
    return oss.str();
}

}  // namespace vec::sql
