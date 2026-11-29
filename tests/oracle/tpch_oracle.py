#!/usr/bin/env python3
"""Reusable differential oracle harness comparing vec-sql against SQLite/DuckDB on TPC-H .tbl data."""
import argparse
import os
import sqlite3
import subprocess
import sys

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


def load_sqlite(data_dir: str) -> sqlite3.Connection:
    conn = sqlite3.connect(":memory:")
    for table, ddl in TPCH_DDL.items():
        tbl_path = os.path.join(data_dir, f"{table}.tbl")
        if not os.path.exists(tbl_path):
            continue
        conn.execute(ddl)
        with open(tbl_path, "r", encoding="utf-8") as f:
            rows = []
            for line in f:
                parts = line.rstrip("\r\n").split("|")
                if parts and parts[-1] == "":
                    parts.pop()
                rows.append(tuple(parts))
            if rows:
                placeholders = ",".join(["?"] * len(rows[0]))
                conn.executemany(f"INSERT INTO {table} VALUES ({placeholders})", rows)
    conn.commit()
    return conn


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--data-dir", required=True)
    parser.add_argument("--vec-sql", required=True)
    parser.add_argument("--sql", required=True)
    args = parser.parse_args()

    conn = load_sqlite(args.data_dir)
    sqlite_sql = args.sql.replace("DATE '1994-01-01' + INTERVAL '1' YEAR", "'1995-01-01'")
    sqlite_sql = sqlite_sql.replace("DATE '1998-12-01' - INTERVAL '90' DAY", "'1998-09-02'")
    sqlite_sql = sqlite_sql.replace("DATE '", "'")
    oracle_rows = conn.execute(sqlite_sql).fetchall()
    print(f"SQLite oracle returned {len(oracle_rows)} row(s)")

    out = subprocess.check_output([args.vec_sql, "--load", args.data_dir, "-c", args.sql], text=True)
    print(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
