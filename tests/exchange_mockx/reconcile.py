"""Reconcile the SORX snapshot with MockX acceptor FIX logs in exchange units."""

import argparse
from collections import Counter, defaultdict
from decimal import Decimal
import json
from pathlib import Path


LOT = Decimal("0.001")
PRICE4 = Decimal("0.0001")
EXPECTED_ASKS = {"A": {100: 2, 102: 9}, "B": {99: 3, 100: 1}}
# Each tuple describes one parent in submission order, using exchange prices and lots.
CASES = {
    "a": [(2, {("A", 100): 2})],
    "split": [(7, {("B", 99): 3, ("B", 100): 1, ("A", 100): 2})],
    "gap": [(6, {("B", 99): 3, ("B", 100): 1}), (1, {("A", 100): 1})],
}


def check(condition, message):
    if not condition:
        raise ValueError(message)


def read_runner(path):
    records = defaultdict(list)
    for line in path.read_text(encoding="utf-8-sig").splitlines():
        words = line.split()
        if words and words[0] in {"BOOK", "PARENT", "CHILD"}:
            records[words[0]].append(dict(word.split("=", 1) for word in words[1:]))
    return records


def read_wire(run_dir):
    orders = {}
    reports = defaultdict(list)
    for path in sorted(run_dir.rglob("*.messages*.log")):
        for line in path.read_bytes().split(b"\n"):
            start = line.find(b"8=FIX.4.4\x01")
            if start == -1:
                continue
            fields = dict(
                field.split("=", 1)
                for field in line[start:].strip().decode("ascii").split("\x01")
                if "=" in field
            )
            msg = fields["35"]
            if msg not in {"D", "8"}:
                continue
            sender, target = fields["49"], fields["56"]
            sor, mockx = (sender, target) if msg == "D" else (target, sender)
            if sor not in {"SOR_A", "SOR_B"}:
                continue  # Independent passive seeder session.
            venue = sor[-1]
            check(mockx == f"MOCKX_{venue}", f"wrong peer on {sor}: {mockx}")
            key = venue, fields["11"]
            if msg == "D":
                check(key not in orders, f"duplicate NewOrderSingle {key}")
                orders[key] = fields
            else:
                reports[key].append(fields)
    return orders, reports


def reconcile_child(key, child, order, reports, seen_exec):
    check(order["55"] == "BTC-USDT" and order["54"] == "1"
          and order["40"] == "2" and order["59"] == "3", f"wrong instrument/side/type/TIF {key}")
    limit = Decimal(order["44"])
    check(0 < limit <= 100, f"unprotected child {key} at {limit}")
    ordered = Decimal(order["38"])
    check(ordered == int(child["ordered"]) * LOT, f"OrderQty disagrees with child {key}")
    cumulative = Decimal(0)
    fills = Counter()
    rows = []
    for report in sorted(reports, key=lambda report: int(report["34"])):
        row = {tag: report[tag] for tag in ("34", "37", "17", "150", "39", "31", "32", "14", "151", "6", "1003")
               if tag in report}
        exec_key = key[0], row["17"]  # Each venue runs a single fresh session.
        payload = (key[1], {tag: value for tag, value in row.items() if tag != "34"})
        if exec_key in seen_exec:
            check(seen_exec[exec_key] == payload, f"conflicting venue ExecID {exec_key}")
            continue
        seen_exec[exec_key] = payload
        if report["150"] == "F":
            price, quantity = Decimal(report["31"]), Decimal(report["32"])
            check(0 < price <= limit and quantity > 0, f"invalid fill {key}")
            cumulative += quantity
            check(cumulative <= ordered and report["39"] == ("2" if cumulative == ordered else "1"),
                  f"fill status disagrees with cumulative quantity {key}")
            fills[(key[0], price)] += quantity / LOT
        else:
            check(report["150"] == "0" and report["39"] == "0", f"unexpected execution {key}")
        check(Decimal(report["14"]) == cumulative and Decimal(report["151"]) == ordered - cumulative,
              f"CumQty/LeavesQty disagree with LastQty {key}")
        rows.append(row)
    # MockX may return an immediate fill as its first response to an IOC.
    check(rows and rows[-1]["39"] == "2", f"missing terminal fill {key}")
    check(cumulative == ordered == int(child["filled"]) * LOT and int(child["risk"]) == 0,
          f"terminal child/risk disagree with exchange {key}")
    return fills, {"venue": key[0], "ClOrdID": key[1], "OrderQty": str(ordered),
                   "Price": str(limit), "reports": rows}


def verify_gap(run_dir):
    gap = json.loads((run_dir / "gap-control" / "gap-evidence.json").read_text())
    check(gap["armed_sequence"] == gap["dropped_first"] and gap["dropped_count"] > 0
          and gap["forwarded_first"] == gap["dropped_first"] + gap["dropped_count"]
          and gap["forwarded_count"] > 0, "missing actual datagram discontinuity")
    cuts = gap["snapshot_cuts"]
    check(len(cuts) >= 2 and cuts[0] <= gap["dropped_first"]
          and cuts[-1] >= gap["forwarded_first"] + gap["forwarded_count"],
          f"fresh snapshot does not cover the observed hole: {cuts}")
    for flag in ("held_recovery", "released_recovery", "seeds_acknowledged"):
        check(gap[flag] is True, f"missing gap observation: {flag}")
    return gap


def admin_asks(path):
    book = json.loads(path.read_text(encoding="utf-8"))
    check(book["bids"] == [], f"unexpected resting bid in {path.name}")
    levels = {}
    for level in book["asks"]:
        price = Decimal(level["price"])
        check(price not in levels and level["order_count"] == 1, f"invalid ask in {path.name}")
        levels[price] = Decimal(level["qty"]) / LOT
    return levels


def reconcile(case, run_dir):
    records = read_runner(run_dir / "runner.log")
    orders, reports = read_wire(run_dir)
    venues = ["A"] if case == "a" else ["A", "B"]
    books = defaultdict(dict)
    for row in records["BOOK"]:
        if row["phase"] == "initial" and row["side"] == "ask":
            levels = books[row["venue"]]
            price = Decimal(row["price4"]) * PRICE4
            check(price not in levels, f"duplicate initial book level {row}")
            levels[price] = int(row["lots"])
    check(books == {v: EXPECTED_ASKS[v] for v in venues}, f"unexpected initial ITCH asks {books}")
    for venue in venues:
        check(books[venue] == admin_asks(run_dir / f"book-{venue}-before.json"),
              f"ITCH / exchange admin book mismatch on {venue}")

    children = {(child["venue"], child["wire"]): child for child in records["CHILD"]}
    check(len(children) == len(records["CHILD"]) and children.keys() == orders.keys() == reports.keys(),
          f"wire/child identities differ: children={list(children)}, orders={list(orders)}, reports={list(reports)}")
    parent_fills = defaultdict(Counter)
    wire_details = []
    seen_exec = {}
    for key, child in children.items():
        fills, wire = reconcile_child(key, child, orders[key], reports[key], seen_exec)
        parent_fills[child["parent"]].update(fills)
        wire_details.append(wire)

    parents = records["PARENT"]
    check(len(parents) == len(CASES[case])
          and {p["id"] for p in parents} == parent_fills.keys(), "unexpected parent set")
    economics = []
    for parent, (requested, expected) in zip(parents, CASES[case]):
        fills = parent_fills[parent["id"]]
        check(fills == expected, f"parent {parent['id']} fill distribution {fills} vs {expected}")
        filled = sum(fills.values())
        notional = sum(price * lots * LOT for (_, price), lots in fills.items())
        vwap = notional / (filled * LOT)
        check(int(parent["requested"]) == requested and int(parent["filled"]) == filled
              and int(parent["remainder"]) == requested - filled and int(parent["open_risk"]) == 0,
              f"parent/risk disagree with venue fills: {parent}")
        if case == "split":
            check(notional == Decimal("0.597") and vwap == Decimal("99.50"), "split economics mismatch")
        economics.append({"parent": parent["id"], "quantity": str(filled * LOT),
                          "notional": str(notional), "vwap": str(vwap)})
    for venue in venues:
        expected_after = Counter(books[venue])
        if case == "gap" and venue == "A":
            expected_after.update({104: 1, 105: 1})
        for fills in parent_fills.values():
            for (filled_venue, price), lots in fills.items():
                if filled_venue == venue:
                    expected_after[price] -= lots
        expected_after = {p: q for p, q in expected_after.items() if q}
        check(expected_after == admin_asks(run_dir / f"book-{venue}-after.json"),
              f"post-trade {venue} book does not reconcile to FIX executions")
    result = {"case": case, "books": records["BOOK"], "parents": parents, "children": records["CHILD"],
              "wire": wire_details, "economics": economics}
    if case == "gap":
        result["gap"] = verify_gap(run_dir)
    return result


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("case", choices=CASES)
    parser.add_argument("run_dir", type=Path)
    args = parser.parse_args()
    print(json.dumps(reconcile(args.case, args.run_dir), indent=2))
