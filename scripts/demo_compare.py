#!/usr/bin/env python3
"""Side-by-side performance comparison: SQLite (row-oriented) vs vec-sql (vectorized + libopt)."""
import argparse
import os
import re
import sqlite3
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gen_sample_tpch import main as _unused  # noqa: F401

TPCH_DDL = {
    "nation": "CREATE TABLE nation (n_nationkey INT, n_name TEXT, n_regionkey INT, n_comment TEXT);",
    "region": "CREATE TABLE region (r_regionkey INT, r_name TEXT, r_comment TEXT);",
    "part": "CREATE TABLE part (p_partkey INT, p_name TEXT, p_mfgr TEXT, p_brand TEXT, p_type TEXT, p_size INT, p_container TEXT, p_retailprice REAL, p_comment TEXT);",
    "supplier": "CREATE TABLE supplier (s_suppkey INT, s_name TEXT, s_address TEXT, s_nationkey INT, s_phone TEXT, s_acctbal REAL, s_comment TEXT);",
    "partsupp": "CREATE TABLE partsupp (ps_partkey INT, ps_suppkey INT, ps_availqty INT, ps_supplycost REAL, ps_comment TEXT);",
    "customer": "CREATE TABLE customer (c_custkey INT, c_name TEXT, c_address TEXT, c_nationkey INT, c_phone TEXT, c_acctbal REAL, c_mktsegment TEXT, c_comment TEXT);",
    "orders": "CREATE TABLE orders (o_orderkey INT, o_custkey INT, o_orderstatus TEXT, o_totalprice REAL, o_orderdate TEXT, o_orderpriority TEXT, o_clerk TEXT, o_shippriority INT, o_comment TEXT);",
    "lineitem": "CREATE TABLE lineitem (l_orderkey INT, l_partkey INT, l_suppkey INT, l_linenumber INT, l_quantity REAL, l_extendedprice REAL, l_discount REAL, l_tax REAL, l_returnflag TEXT, l_linestatus TEXT, l_shipdate TEXT, l_commitdate TEXT, l_receiptdate TEXT, l_shipinstruct TEXT, l_shipmode TEXT, l_comment TEXT);",
}

QUERIES = {
    "Q1": (
        "SELECT l_returnflag, l_linestatus, SUM(l_quantity), SUM(l_extendedprice), "
        "SUM(l_extendedprice * (1 - l_discount)), SUM(l_extendedprice * (1 - l_discount) * (1 + l_tax)), "
        "AVG(l_quantity), AVG(l_extendedprice), AVG(l_discount), COUNT(*) "
        "FROM lineitem WHERE l_shipdate <= '1998-09-02' "
        "GROUP BY l_returnflag, l_linestatus ORDER BY l_returnflag, l_linestatus;"
    ),
    "Q3": (
        "SELECT l_orderkey, SUM(l_extendedprice * (1 - l_discount)) AS revenue, o_orderdate, o_shippriority "
        "FROM customer, orders, lineitem "
        "WHERE c_mktsegment = 'BUILDING' AND c_custkey = o_custkey AND l_orderkey = o_orderkey "
        "AND o_orderdate < '1995-03-15' AND l_shipdate > '1995-03-15' "
        "GROUP BY l_orderkey, o_orderdate, o_shippriority ORDER BY revenue DESC, o_orderdate ASC LIMIT 10;"
    ),
    "Q5": (
        "SELECT n_name, SUM(l_extendedprice * (1 - l_discount)) AS revenue "
        "FROM customer, orders, lineitem, supplier, nation, region "
        "WHERE c_custkey = o_custkey AND l_orderkey = o_orderkey AND l_suppkey = s_suppkey "
        "AND c_nationkey = s_nationkey AND s_nationkey = n_nationkey AND n_regionkey = r_regionkey "
        "AND r_name = 'ASIA' AND o_orderdate >= '1995-01-01' AND o_orderdate < '1996-01-01' "
        "GROUP BY n_name ORDER BY revenue DESC;"
    ),
    "Q6": (
        "SELECT SUM(l_extendedprice * l_discount) AS revenue FROM lineitem "
        "WHERE l_shipdate >= '1994-01-01' AND l_shipdate < '1995-01-01' "
        "AND l_discount BETWEEN 0.05 AND 0.07 AND l_quantity < 24;"
    ),
    "Q9": (
        "SELECT nation, o_year, SUM(amount) AS sum_profit FROM ("
        "SELECT n_name AS nation, SUBSTR(o_orderdate, 1, 4) AS o_year, "
        "l_extendedprice * (1 - l_discount) - ps_supplycost * l_quantity AS amount "
        "FROM part, supplier, lineitem, partsupp, orders, nation "
        "WHERE s_suppkey = l_suppkey AND ps_suppkey = l_suppkey AND ps_partkey = l_partkey "
        "AND p_partkey = l_partkey AND o_orderkey = l_orderkey AND s_nationkey = n_nationkey "
        "AND p_name LIKE '%green%') AS profit "
        "GROUP BY nation, o_year ORDER BY nation, o_year DESC;"
    ),
    "Q10": (
        "SELECT c_custkey, c_name, SUM(l_extendedprice * (1 - l_discount)) AS revenue, "
        "c_acctbal, n_name, c_address, c_phone, c_comment "
        "FROM customer, orders, lineitem, nation "
        "WHERE c_custkey = o_custkey AND l_orderkey = o_orderkey "
        "AND o_orderdate >= '1993-10-01' AND o_orderdate < '1994-01-01' "
        "AND l_returnflag = 'R' AND c_nationkey = n_nationkey "
        "GROUP BY c_custkey, c_name, c_acctbal, c_phone, n_name, c_address, c_comment "
        "ORDER BY revenue DESC LIMIT 20;"
    ),
    "Q12": (
        "SELECT l_shipmode, "
        "SUM(CASE WHEN o_orderpriority = '1-URGENT' OR o_orderpriority = '2-HIGH' THEN 1 ELSE 0 END), "
        "SUM(CASE WHEN o_orderpriority <> '1-URGENT' AND o_orderpriority <> '2-HIGH' THEN 1 ELSE 0 END) "
        "FROM orders, lineitem WHERE o_orderkey = l_orderkey AND l_shipmode IN ('MAIL', 'SHIP') "
        "AND l_commitdate < l_receiptdate AND l_shipdate < l_commitdate "
        "AND l_receiptdate >= '1994-01-01' AND l_receiptdate < '1995-01-01' "
        "GROUP BY l_shipmode ORDER BY l_shipmode;"
    ),
    "Q14": (
        "SELECT 100.00 * SUM(CASE WHEN p_type LIKE 'PROMO%' THEN l_extendedprice * (1 - l_discount) ELSE 0 END) "
        "/ SUM(l_extendedprice * (1 - l_discount)) FROM lineitem, part "
        "WHERE l_partkey = p_partkey AND l_shipdate >= '1995-09-01' AND l_shipdate < '1995-10-01';"
    ),
    "Q18": (
        "SELECT c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice, SUM(l_quantity) "
        "FROM customer, orders, lineitem "
        "WHERE o_orderkey IN (SELECT l_orderkey FROM lineitem GROUP BY l_orderkey HAVING SUM(l_quantity) > 300) "
        "AND c_custkey = o_custkey AND o_orderkey = l_orderkey "
        "GROUP BY c_name, c_custkey, o_orderkey, o_orderdate, o_totalprice "
        "ORDER BY o_totalprice DESC, o_orderdate LIMIT 100;"
    ),
    "Q19": (
        "SELECT SUM(l_extendedprice * (1 - l_discount)) FROM lineitem, part "
        "WHERE (p_partkey = l_partkey AND p_brand = 'Brand#12' AND p_container IN ('SM CASE', 'SM BOX', 'SM PACK', 'SM PKG') "
        "AND l_quantity >= 1 AND l_quantity <= 11 AND p_size BETWEEN 1 AND 5 AND l_shipmode IN ('AIR', 'AIR REG') AND l_shipinstruct = 'DELIVER IN PERSON') "
        "OR (p_partkey = l_partkey AND p_brand = 'Brand#23' AND p_container IN ('MED BAG', 'MED BOX', 'MED PKG', 'MED PACK') "
        "AND l_quantity >= 10 AND l_quantity <= 20 AND p_size BETWEEN 1 AND 10 AND l_shipmode IN ('AIR', 'AIR REG') AND l_shipinstruct = 'DELIVER IN PERSON') "
        "OR (p_partkey = l_partkey AND p_brand = 'Brand#34' AND p_container IN ('LG CASE', 'LG BOX', 'LG PACK', 'LG PKG') "
        "AND l_quantity >= 20 AND l_quantity <= 30 AND p_size BETWEEN 1 AND 15 AND l_shipmode IN ('AIR', 'AIR REG') AND l_shipinstruct = 'DELIVER IN PERSON');"
    ),
}


def load_sqlite(data_dir: str) -> sqlite3.Connection:
    conn = sqlite3.connect(":memory:")
    for table, ddl in TPCH_DDL.items():
        path = os.path.join(data_dir, f"{table}.tbl")
        if not os.path.exists(path):
            continue
        conn.execute(ddl)
        with open(path, "r", encoding="utf-8") as f:
            rows = []
            for line in f:
                parts = line.rstrip("\r\n").split("|")
                if parts and parts[-1] == "":
                    parts.pop()
                rows.append(tuple(parts))
            if rows:
                ph = ",".join(["?"] * len(rows[0]))
                conn.executemany(f"INSERT INTO {table} VALUES ({ph})", rows)
    conn.commit()
    return conn


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--data-dir", default="data/tpch-demo")
    parser.add_argument("--rows", type=int, default=50000)
    parser.add_argument("--vec-sql", default="./build-release/vec-sql")
    args = parser.parse_args()

    if not os.path.exists(os.path.join(args.data_dir, "lineitem.tbl")):
        gen_script = os.path.join(os.path.dirname(os.path.abspath(__file__)), "gen_sample_tpch.py")
        subprocess.check_call([sys.executable, gen_script, "--out-dir", args.data_dir, "--scale-rows", str(args.rows)])

    print(f"Loading {args.data_dir} into SQLite (in-memory)...")
    conn = load_sqlite(args.data_dir)
    sqlite_ms = {}
    for qname, sql in QUERIES.items():
        t0 = time.perf_counter()
        conn.execute(sql).fetchall()
        sqlite_ms[qname] = (time.perf_counter() - t0) * 1000.0

    print(f"Running {args.vec_sql} (.benchmark tpch)...")
    out = subprocess.check_output([args.vec_sql, "--load", args.data_dir, "-c", ".benchmark tpch"], text=True)

    vec_ms = {}
    for line in out.splitlines():
        m = re.match(r"^(Q\d+)\s+(?:PASS|FAIL)\s+\d+\s+([0-9.]+)\s+", line.strip())
        if m:
            vec_ms[m.group(1)] = float(m.group(2))

    print("\n=== SQLite (Row-Oriented) vs vec-sql (Vectorized + libopt) ===")
    print(f"{'Query':<8} {'SQLite (ms)':>12} {'vec-sql (ms)':>13} {'Speedup':>10}")
    print("-" * 46)
    tot_sql = 0.0
    tot_vec = 0.0
    for qname in QUERIES:
        sm = sqlite_ms[qname]
        vm = vec_ms.get(qname, float("nan"))
        tot_sql += sm
        tot_vec += vm
        sp = sm / vm if vm > 0 else float("nan")
        print(f"{qname:<8} {sm:>12.2f} {vm:>13.2f} {sp:>9.2f}x")
    print("-" * 46)
    print(f"{'TOTAL':<8} {tot_sql:>12.2f} {tot_vec:>13.2f} {tot_sql / tot_vec:>9.2f}x")
    return 0


if __name__ == "__main__":
    sys.exit(main())
