"""Build the self-contained notices page embedded in the Windows client."""

from html import escape
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[2]
OUTPUT = ROOT / "client" / "native" / "notices.html"

LICENSE_FILES = [
    ("LICENSE", "PicoWisp license"),
    ("licenses/GCC-COPYING.RUNTIME.txt", "GCC runtime library exception"),
    ("licenses/GCC-COPYING3.txt", "GCC General Public License 3"),
    ("licenses/Pico-SDK.txt", "Pico SDK"),
    ("licenses/Pico-printf.txt", "Pico printf"),
    ("licenses/TinyUSB.txt", "TinyUSB"),
    ("licenses/lwIP.txt", "lwIP"),
    ("licenses/cyw43-driver-LICENSE.RP.txt", "cyw43-driver - Raspberry Pi license"),
    ("licenses/cyw43-driver-LICENSE.txt", "cyw43-driver - driver license"),
    ("licenses/newlib-COPYING.NEWLIB.txt", "Newlib runtime library"),
    ("client/native/third_party/webview2/LICENSE.txt", "Microsoft Edge WebView2 SDK license"),
    ("client/native/third_party/webview2/NOTICE.txt", "Microsoft Edge WebView2 SDK notice"),
]

ANCHORS = {path: f"license-{index}" for index, (path, _) in enumerate(LICENSE_FILES)}

INLINE = re.compile(r"\[([^\]]+)\]\(([^)]+)\)|`([^`]+)`|\*\*([^*]+)\*\*")


def inline(text):
    result = []
    end = 0
    for match in INLINE.finditer(text):
        result.append(escape(text[end:match.start()]))
        label, target, code, bold = match.groups()
        if label is not None:
            content = inline(label)
            target = target.removeprefix("./")
            if target in ANCHORS:
                result.append(f'<a href="#{ANCHORS[target]}">{content}</a>')
            elif target.startswith(("https://", "http://", "mailto:")):
                result.append(f'<a href="{escape(target, quote=True)}" target="_blank" rel="noopener">{content}</a>')
            else:
                result.append(content)
        elif code is not None:
            result.append(f"<code>{escape(code)}</code>")
        else:
            result.append(f"<strong>{inline(bold)}</strong>")
        end = match.end()
    result.append(escape(text[end:]))
    return "".join(result)


def table_cells(line):
    return [cell.strip() for cell in line.strip().strip("|").split("|")]


def render_markdown(source):
    lines = source.splitlines()
    result = []
    index = 0
    while index < len(lines):
        line = lines[index]
        if not line.strip():
            index += 1
            continue
        heading = re.match(r"^(#{1,6})\s+(.*)$", line)
        if heading:
            level = min(6, len(heading.group(1)) + 1)
            result.append(f"<h{level}>{inline(heading.group(2))}</h{level}>")
            index += 1
            continue
        if line.startswith("|") and index + 1 < len(lines) and re.match(r"^\|\s*:?-+", lines[index + 1]):
            result.append('<div class="table-wrap"><table><thead><tr>')
            result.extend(f"<th>{inline(cell)}</th>" for cell in table_cells(line))
            result.append("</tr></thead><tbody>")
            index += 2
            while index < len(lines) and lines[index].startswith("|"):
                result.append("<tr>")
                result.extend(f"<td>{inline(cell)}</td>" for cell in table_cells(lines[index]))
                result.append("</tr>")
                index += 1
            result.append("</tbody></table></div>")
            continue
        if line.startswith("- "):
            result.append("<ul>")
            while index < len(lines) and lines[index].startswith("- "):
                result.append(f"<li>{inline(lines[index][2:])}</li>")
                index += 1
            result.append("</ul>")
            continue
        paragraph = [line.strip()]
        index += 1
        while (index < len(lines) and lines[index].strip() and not lines[index].startswith(("#", "|", "- "))):
            paragraph.append(lines[index].strip())
            index += 1
        result.append(f"<p>{inline(' '.join(paragraph))}</p>")
    return "\n".join(result)


STYLE = """
:root { color-scheme: light dark; --bg: #fff; --fg: #202b36; --muted: #5b6672; --border: #dce3ea;
        --soft: #f4f7fa; --link: #1668c7; }
@media (prefers-color-scheme: dark) {
  :root { --bg: #171b21; --fg: #e6edf3; --muted: #9ba8b4; --border: #35404b; --soft: #202730; --link: #74b9ff; }
}
* { box-sizing: border-box; }
body { margin: 0; background: var(--bg); color: var(--fg); font: 15px/1.6 "Segoe UI", sans-serif; }
main { max-width: 1100px; margin: 0 auto; padding: 28px 34px 48px; }
h1 { margin: 0 0 14px; font-size: 27px; letter-spacing: -0.02em; }
h2 { margin: 30px 0 12px; padding-bottom: 7px; border-bottom: 1px solid var(--border); font-size: 20px; }
h3 { margin: 0 0 10px; font-size: 16px; }
p { margin: 9px 0; }
a { color: var(--link); text-decoration: none; }
a:hover { text-decoration: underline; }
code { padding: 1px 4px; border-radius: 4px; background: var(--soft); font: 0.9em Consolas, monospace; }
.table-wrap { overflow-x: auto; margin: 12px 0 18px; }
table { width: 100%; border-collapse: collapse; font-size: 13.5px; }
th, td { padding: 8px 10px; border: 1px solid var(--border); text-align: left; vertical-align: top; }
th { background: var(--soft); font-weight: 600; }
section { margin-top: 24px; }
.file { margin-left: 8px; color: var(--muted); font: 12px Consolas, monospace; }
pre { margin: 0; padding: 16px 18px; border: 1px solid var(--border); border-radius: 6px; background: var(--soft);
      color: var(--fg); font: 12.5px/1.55 Consolas, monospace; white-space: pre-wrap; overflow-wrap: anywhere; }
"""


def main():
    notices = (ROOT / "THIRD_PARTY_NOTICES.md").read_text(encoding="utf-8")
    parts = [
        "<!doctype html>",
        '<html lang="en"><head><meta charset="utf-8">',
        '<meta name="viewport" content="width=device-width, initial-scale=1">',
        "<title>PicoWisp - Licenses and notices</title>",
        f"<style>{STYLE}</style></head><body><main>",
        render_markdown(notices),
        "<h2>Full license texts</h2>",
    ]
    for path, label in LICENSE_FILES:
        text = (ROOT / path).read_text(encoding="utf-8")
        text = "\n".join(line.expandtabs(4).rstrip() for line in text.splitlines())
        parts.append(f'<section id="{ANCHORS[path]}"><h3>{escape(label)}<span class="file">{escape(path)}</span></h3>')
        parts.append(f"<pre>{escape(text)}</pre></section>")
    parts.append("</main></body></html>")
    OUTPUT.write_text("\n".join(parts) + "\n", encoding="utf-8", newline="\n")
    print(f"Built {OUTPUT.relative_to(ROOT)} ({OUTPUT.stat().st_size} bytes)")


if __name__ == "__main__":
    main()
