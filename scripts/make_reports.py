"""Build analysis/<report>.md from a short hand-written notes file plus the generated tables.

usage: python3 scripts/make_reports.py

For each report name below:
  - reads analysis/notes/<name>.md (the written findings, kept short)
  - replaces every {{table:<path>}} in it with the contents of results/tables/<path>.md
  - if the notes file is missing, writes a report made of every table in results/tables/<phase>/
  - writes analysis/<name>.md
"""
import glob, os, re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TABLES = os.path.join(ROOT, "results", "tables")
REPORTS = {"v1-report": "v1", "v2-report": "v2", "v3-report": "v3", "v4-report": "v4",
           "final-recommendation": None}


def table(path):
    f = os.path.join(TABLES, path if path.endswith(".md") else path + ".md")
    return open(f).read().strip() if os.path.exists(f) else f"_(table {path} not generated)_"


def main():
    for name, phase in REPORTS.items():
        notes = os.path.join(ROOT, "analysis", "notes", name + ".md")
        if os.path.exists(notes):
            text = re.sub(r"\{\{table:([^}]+)\}\}", lambda m: table(m.group(1).strip()), open(notes).read())
        elif phase:
            parts = [f"# {phase.upper()} report\n", "_No notes written yet; generated tables only._\n"]
            for f in sorted(glob.glob(os.path.join(TABLES, phase, "*.md"))):
                parts.append(f"## {os.path.basename(f)[:-3]}\n\n{open(f).read().strip()}\n")
            text = "\n".join(parts)
        else:
            continue
        out = os.path.join(ROOT, "analysis", name + ".md")
        open(out, "w").write(text.rstrip() + "\n")
        print("wrote", os.path.relpath(out, ROOT))


if __name__ == "__main__":
    main()
