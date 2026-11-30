#!/usr/bin/env python3
"""Generate a small self-contained TPC-H .tbl dataset for interactive vec-sql demos."""
import argparse
import datetime
import os


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--out-dir", default="data/tpch-sample")
    parser.add_argument("--scale-rows", type=int, default=2000, help="Number of lineitem rows")
    args = parser.parse_args()

    os.makedirs(args.out_dir, exist_ok=True)

    with open(os.path.join(args.out_dir, "region.tbl"), "w", encoding="utf-8") as f:
        for i, name in enumerate(["AFRICA", "AMERICA", "ASIA", "EUROPE", "MIDDLE EAST"]):
            f.write(f"{i}|{name}|region_{i}|\n")

    with open(os.path.join(args.out_dir, "nation.tbl"), "w", encoding="utf-8") as f:
        for i in range(25):
            name = "INDIA" if i == 10 else f"NATION_{i}"
            f.write(f"{i}|{name}|{i % 5}|nation_{i}|\n")

    with open(os.path.join(args.out_dir, "supplier.tbl"), "w", encoding="utf-8") as f:
        for i in range(1, 51):
            nkey = 10 if i % 5 == 0 else (i % 25)
            f.write(f"{i}|Supplier#{i:04d}|Addr {i}|{nkey}|111-222-{i:04d}|{100.0 + i:.2f}|sup|\n")

    with open(os.path.join(args.out_dir, "part.tbl"), "w", encoding="utf-8") as f:
        for i in range(1, 101):
            pname = "forest green steel" if i % 3 == 0 else "crimson red tin"
            brand = "Brand#12" if i % 3 == 0 else ("Brand#23" if i % 3 == 1 else "Brand#34")
            ptype = "PROMO COPPER" if i % 2 == 0 else "STANDARD TIN"
            pcont = "SM CASE" if i % 3 == 0 else ("MED BOX" if i % 3 == 1 else "LG CASE")
            psize = (i % 15) + 1
            f.write(f"{i}|{pname}|Manufacturer#1|{brand}|{ptype}|{psize}|{pcont}|{50.0 + i:.2f}|part|\n")

    with open(os.path.join(args.out_dir, "partsupp.tbl"), "w", encoding="utf-8") as f:
        for p in range(1, 101):
            s = ((p - 1) % 50) + 1
            f.write(f"{p}|{s}|50|{10.0 + (p % 20):.2f}|ps|\n")

    with open(os.path.join(args.out_dir, "customer.tbl"), "w", encoding="utf-8") as f:
        for i in range(1, 101):
            nkey = 10 if i % 5 == 0 else (i % 25)
            seg = "BUILDING" if i % 2 == 0 else "AUTOMOBILE"
            f.write(f"{i}|Customer#{i:04d}|Addr {i}|{nkey}|333-444-{i:04d}|{500.0 + i:.2f}|{seg}|cust|\n")

    base = datetime.date(1993, 1, 1)
    n_orders = max(100, args.scale_rows // 4)
    with open(os.path.join(args.out_dir, "orders.tbl"), "w", encoding="utf-8") as f:
        for o in range(1, n_orders + 1):
            ckey = ((o - 1) % 100) + 1
            status = "O" if o % 2 == 0 else "F"
            # Cover 1993-11 (Q10), 1994-05 (Q3/Q9/Q12), 1995-06 (Q5)
            if o % 3 == 0:
                odate = datetime.date(1993, 11, 1)
            elif o % 3 == 1:
                odate = datetime.date(1994, 5, 1)
            else:
                odate = datetime.date(1995, 6, 1)
            prio = "1-URGENT" if o % 2 == 0 else "5-LOW"
            f.write(f"{o}|{ckey}|{status}|{2000.0 + (o % 5000):.2f}|{odate.isoformat()}|{prio}|Clerk#1|0|ord|\n")

    with open(os.path.join(args.out_dir, "lineitem.tbl"), "w", encoding="utf-8") as f:
        for idx in range(args.scale_rows):
            okey = (idx % n_orders) + 1
            pkey = (idx % 100) + 1
            skey = ((pkey - 1) % 50) + 1
            lnum = (idx // n_orders) + 1
            qty = 310.0 if (okey == 1 and lnum == 1) else float((idx % 25) + 1)
            price = qty * 100.0
            disc = (idx % 11) * 0.01
            rf = "R" if idx % 3 == 0 else ("A" if idx % 3 == 1 else "N")
            ls = "O" if idx % 2 == 0 else "F"
            if idx % 5 == 0:
                ship = datetime.date(1994, 3, 1)
            elif idx % 5 == 1:
                ship = datetime.date(1995, 9, 15)
            elif idx % 5 == 2:
                ship = datetime.date(1994, 5, 1)
            elif idx % 5 == 3:
                ship = datetime.date(1993, 11, 15)
            else:
                ship = base + datetime.timedelta(days=(idx * 7) % 1800)
            commit = ship + datetime.timedelta(days=15)
            receipt = commit + datetime.timedelta(days=15)
            mode = "MAIL" if idx % 3 == 0 else ("SHIP" if idx % 3 == 1 else "AIR")
            f.write(
                f"{okey}|{pkey}|{skey}|{lnum}|{qty:.1f}|{price:.2f}|{disc:.2f}|0.04|"
                f"{rf}|{ls}|{ship.isoformat()}|{commit.isoformat()}|{receipt.isoformat()}|"
                f"DELIVER IN PERSON|{mode}|li|\n"
            )

    print(f"Generated sample TPC-H .tbl dataset in {args.out_dir} ({args.scale_rows} lineitem rows)")


if __name__ == "__main__":
    main()
