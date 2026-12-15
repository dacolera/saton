#!/usr/bin/env python3
"""compat_page.py OUT_DIR SUMMARY[:BUILD] [SUMMARY[:BUILD] ...]

Builds the compatibility list served by GitHub Pages from the summary.tsv
files written by tools/sweep.sh. A later file overrides an earlier one for
the games it holds, so a full sweep can be followed by reruns of a few discs
on a newer build. Hand-written notes, and a status checked by hand, come
from tools/compat_notes.tsv (game, status or empty, note).

Writes OUT_DIR/index.html (the page, data inside) and OUT_DIR/compat.tsv.
"""
import html, json, os, re, sys, datetime

HERE = os.path.dirname(os.path.abspath(__file__))
BIOS = "JP 1.01"

# sweep result -> status shown, in the order of the legend
STATUS = {
    "ok": "Funciona",
    "frozen": "Imagem parada",
    "black": "Tela preta",
    "anomaly": "Trava",
    "needs": "Precisa de periférico",
    "crash": "Trava",
}
ORDER = ["Funciona", "Imagem parada", "Tela preta", "Trava", "Precisa de periférico"]

PAL = ("Europe", "France", "Germany", "Spain", "Italy", "UK", "Australia",
       "Netherlands", "Sweden", "En,", "Fr,", "De,")
NTSCU = ("USA", "Brazil", "Canada")


def region(name):
    tags = " ".join(re.findall(r"\(([^)]*)\)", name))
    if any(t in tags for t in NTSCU):
        return "NTSC-U"
    if any(t in tags for t in PAL):
        return "PAL"
    return "NTSC-J"


def reason_pt(status, detail):
    if status == "ok" and detail.startswith("menu:"):
        return "No fim do teste estava num menu que espera outra escolha além de Start e A."
    m = re.search(r"unchanged for (\d+) seconds", detail)
    if status == "frozen" and m:
        return "Imagem igual por %s s no fim do teste, sem reagir a nenhum botão." % m.group(1)
    m = re.search(r"illegal instruction at ([0-9A-F]+)", detail)
    if m:
        cpu = "slave" if "slave" in detail else "master"
        return "SH-2 %s executou instrução inválida em %s." % (cpu, m.group(1))
    m = re.search(r"took no interrupt for (\d+) frames", detail)
    if m:
        return "SH-2 master ficou %s quadros sem interrupção." % m.group(1)
    if status == "needs":
        return "Precisa do cartucho ROM do jogo, que o emulador ainda não tem."
    if status == "black":
        return "Tela preta no fim do teste."
    return ""


def main():
    out, sources = sys.argv[1], sys.argv[2:]
    games = {}
    for src in sources:
        path, _, build = src.partition(":")
        for line in open(path, encoding="utf-8"):
            f = line.rstrip("\n").split("\t")
            if len(f) < 2:
                continue
            detail = f[4] if len(f) > 4 else ""
            games[f[0]] = {"status": f[1], "detail": detail, "build": build}

    notes = {}
    npath = os.path.join(HERE, "compat_notes.tsv")
    for line in open(npath, encoding="utf-8"):
        if not line.strip() or line.startswith("#"):
            continue
        f = line.rstrip("\n").split("\t")
        notes[f[0]] = (f[1], f[2] if len(f) > 2 else "")

    rows = []
    for name in sorted(games, key=str.lower):
        g = games[name]
        status = STATUS.get(g["status"], g["status"])
        note = reason_pt(g["status"], g["detail"])
        if name in notes:
            st, n = notes[name]
            if st:
                status = st
            note = n or note
        rows.append({"g": name, "r": region(name), "s": status, "b": BIOS,
                     "n": note, "v": g["build"]})

    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "compat.tsv"), "w", encoding="utf-8") as t:
        t.write("jogo\tregião\tstatus\tbios\tnotas\tbuild\n")
        for r in rows:
            t.write("\t".join([r["g"], r["r"], r["s"], r["b"], r["n"], r["v"]]) + "\n")

    counts = {s: sum(1 for r in rows if r["s"] == s) for s in ORDER}
    today = datetime.date.today().strftime("%d/%m/%Y")
    page = open(os.path.join(HERE, "compat_template.html"), encoding="utf-8").read()
    page = page.replace("@@DATA@@", json.dumps(rows, ensure_ascii=False).replace("</", "<\\/"))
    page = page.replace("@@ORDER@@", json.dumps(ORDER, ensure_ascii=False))
    page = page.replace("@@TOTAL@@", str(len(rows)))
    page = page.replace("@@OK@@", str(counts["Funciona"]))
    page = page.replace("@@PCT@@", ("%.1f" % (100.0 * counts["Funciona"] / max(1, len(rows)))).replace(".", ","))
    page = page.replace("@@DATE@@", html.escape(today))
    with open(os.path.join(out, "index.html"), "w", encoding="utf-8") as h:
        h.write(page)
    print(len(rows), "games;", ", ".join("%s %d" % (s, counts[s]) for s in ORDER))


if __name__ == "__main__":
    main()
