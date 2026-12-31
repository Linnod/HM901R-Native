"""Render an offline snapshot of a battery charge or discharge log. No player connection."""
import argparse
import csv
from html import escape
from pathlib import Path
import webbrowser

OUT = Path(__file__).resolve().parents[2] / "out" / "l1"

PAGE = """<!doctype html>
<html lang="en"><meta charset="utf-8">
<title>HM901R · {kind}</title>
<style>
body{{margin:24px;background:#f3f6fa;color:#172d42;font:15px "Segoe UI",sans-serif}}
h1{{font-size:23px;margin:0}}p{{color:#496177}}
table{{width:100%;border-spacing:0;background:white;white-space:nowrap;
font-variant-numeric:tabular-nums;text-align:right}}
th,td{{padding:9px 12px;border-bottom:1px solid #e3eaf0}}
th{{position:sticky;top:0;background:#18344c;color:white;font-size:14px}}
tr:nth-child(even){{background:#f8fafc}}tr:hover{{background:#e2f1ff}}
td:nth-child(3){{color:#006956;font-weight:bold}}
tbody tr:first-child{{background:#cef4e7}}
tbody tr.error{{background:#ffe5d9;color:#842d0b;text-align:left}}
</style>
<h1>HM901R · {kind}</h1>
<p>{name} · {count} samples · Newest first · Snapshot at {stamp}</p>
<p>{flow} is based on the change in QH since the first valid CSV sample.
Negative current means discharge. Run battery.cmd again to refresh the report.</p>
<table><thead><tr>
<th>Time</th><th>Elapsed<br>h:mm</th><th>RepSOC<br>%</th><th>VFSOC<br>%</th>
<th>Controller<br>%</th><th>Voltage<br>mV</th><th>Current<br>mA</th>
<th>Average current<br>mA</th><th>{flow}<br>mAh</th><th>Remaining<br>mAh</th>
<th>Chip<br>°C</th><th>Player</th><th>{extra}</th><th>Connection<br>retries</th>
</tr></thead><tbody>{body}</tbody></table></html>"""


def render(path):
    with path.open(encoding="utf-8-sig", newline="") as stream:
        rows = list(csv.DictReader(stream))
    if rows and None in rows[-1].values():
        rows.pop()  # The logger may still be writing this row.
    if not rows:
        raise ValueError("No complete samples yet")
    charge = "net_mAh" in rows[0]
    body = []
    baseline = None
    count = 0
    for row in rows:
        stamp = row["end"] or row["start"]
        minutes = int(float(row["elapsed_s"]) // 60)
        cells = [stamp[11:19], f"{minutes // 60}:{minutes % 60:02}"]
        if row["result"] != "ok":
            message = escape(row["result"] + " " + row["error"])
            body.append(f'<tr class="error"><td>{escape(cells[0])}</td><td colspan="13">{message}</td></tr>')
            continue
        count += 1
        used = "—"
        if charge:
            used = row["net_mAh"]
        elif row.get("raw_4D"):
            qh = int(row["raw_4D"], 16)
            if baseline is None:
                baseline = qh
            # Signed 16-bit counter difference at 0.5 mAh per count.
            used = f"{((baseline - qh + 32768) % 65536 - 32768) / 2:.1f}"
        for key, digits in (("soc", 2), ("vfsoc", 2), ("info", 0), ("mV", 0),
                            ("current", 1), ("avg", 1)):
            cells.append(f"{float(row[key]):.{digits}f}" if row.get(key) else "—")
        mode = {"0": "Stopped", "1": "Playing", "2": "Paused"}.get(row["mode"], "—")
        temp = row.get("die_temp")
        cells.extend([used, f"{float(row['cap']):.1f}", f"{float(temp):.2f}" if temp else "—",
                      mode, row["fq"] if charge else row["volume"], row["retries"]])
        body.append("<tr>" + "".join(f"<td>{escape(v)}</td>" for v in cells) + "</tr>")
    return PAGE.format(kind="Battery charging" if charge else "Battery discharge", flow="Net charge" if charge else "Charge used",
                       extra="FQ" if charge else "Volume",
                       name=escape(path.name), count=count, stamp=escape(stamp[:19].replace("T", " ")),
                       body="\n".join(reversed(body)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", nargs="?", type=Path)
    parser.add_argument("--no-open", action="store_true")
    args = parser.parse_args()
    logs = (p for kind in ("charge", "discharge") for p in OUT.glob(f"fg-{kind}-*.csv"))
    path = args.csv or max(logs, key=lambda p: p.stat().st_mtime_ns, default=None)
    if not path or path.suffix.lower() != ".csv":
        parser.error("Select a gauge CSV or start a log first")
    target = OUT / (path.stem + ".html")
    try:
        page = render(path)
        OUT.mkdir(parents=True, exist_ok=True)
        target.write_text(page, encoding="utf-8")
    except (OSError, ValueError, KeyError, csv.Error) as exc:
        parser.error(str(exc))
    print(target)
    if not args.no_open:
        webbrowser.open(target.as_uri())


if __name__ == "__main__":
    main()
