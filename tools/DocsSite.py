"""문서 위키(mkdocs.yml)의 MkDocs 훅. docs/의 원본은 바꾸지 않고 빌드할 때만 고칩니다.

- GitHub식 목록(앞에 빈 줄이 없거나 2칸 들여쓰기)을 Python-Markdown이 읽는 4칸 형식으로 바꿉니다.
- 대문(docs/README.md)에서 글자가 파일 이름뿐인 링크는 메뉴 이름으로 보여 줍니다.
- 본문의 `docs/이름.md` 표기를 그 문서로 가는 링크로 만듭니다.
- 저장소의 README.md와 engine/README.md를 위키 문서로 넣고, docs/ 밖을 가리키는 링크는 GitHub로 보냅니다.
- docs/plans의 "[상태] 이름.md"를 상태별 메뉴로 묶고, 주소에서는 상태를 뺍니다(상태가 바뀌어도 주소 유지).
"""

import posixpath
import re
from pathlib import Path
from urllib.parse import quote, unquote

from mkdocs.structure.files import File

ROOT = Path(__file__).resolve().parent.parent
EXTERNAL = {"introduction.md": "README.md", "engine.md": "engine/README.md"}
PLAN = re.compile(r"plans/\[(.+?)\] (.+)\.md")
STATES = ("진행", "보류", "종료")

FENCE = re.compile(r"\s*(`{3,}|~{3,})")
ITEM = re.compile(r"( *)([-*+]|\d+[.)])( +)(?=\S)")
CODE = re.compile(r"(`+)(?!`)(.+?)(?<!`)\1(?!`)")
NAMED = re.compile(r"\[([\w-]+\.md)\]\(\1\)")
LINK = re.compile(r"(\]\()(?:<([^>]+)>|([^)\s]+))(\))")


titles = {}  # 문서 → 메뉴 이름


def collect_titles(nav):
    for name, value in ((n, v) for entry in nav for n, v in entry.items()):
        if isinstance(value, list):
            collect_titles(value)
        else:
            titles[value] = name


def on_config(config):
    plans = {}
    for path in sorted((ROOT / "docs/plans").glob("*.md")):
        match = PLAN.fullmatch(f"plans/{path.name}")
        if not match:
            raise ValueError(f"docs/plans 파일 이름이 '[상태] 이름.md'가 아닙니다: {path.name}")
        plans.setdefault(match[1], []).append({match[2]: f"plans/{path.name}"})
    menu = next(entry["계획"] for entry in config.nav if isinstance(entry, dict) and "계획" in entry)
    order = [s for s in STATES if s in plans] + [s for s in plans if s not in STATES]
    menu.extend({state: plans[state]} for state in order)
    collect_titles(config.nav)
    return config


def on_files(files, config):
    for uri, source in EXTERNAL.items():
        files.append(File.generated(config, uri, content=(ROOT / source).read_text(encoding="utf-8")))
    for file in files.documentation_pages():
        if match := PLAN.fullmatch(file.src_uri):
            file.dest_uri = f"plans/{match[2].replace(' ', '-')}/index.html"
    return files


def on_pre_page(page, config, files):
    if source := EXTERNAL.get(page.file.src_uri):
        page.edit_url = f"{config.repo_url}/edit/master/{source}"
    return page


def on_page_markdown(markdown, page, config, files):
    uri = page.file.src_uri
    source = EXTERNAL.get(uri, f"docs/{uri}")
    return "\n".join(convert(markdown.splitlines(), lambda s: link(s, uri, source, config, files)))


def convert(lines, inline):
    """목록 깊이를 따라가며 줄마다 들여쓰기를 4칸 단위로 다시 맞춥니다."""
    out = []
    stack = []  # 열린 목록 항목들의 (표시 위치, 내용 위치)
    fence = None  # (닫는 표시, 원래 들여쓰기, 새 들여쓰기)
    blank = True
    block = 0  # 빈 줄 뒤 첫 줄의 목록 깊이
    kinds = {}  # 깊이 → 마지막 항목이 번호 목록인지
    for line in lines:
        if fence:
            mark, old, new = fence
            body = line[min(old, len(line) - len(line.lstrip())):]
            out.append(" " * new + body if body else "")
            if body.strip().startswith(mark) and not body.strip().strip(mark[0]):
                fence = None
            continue
        if not line.strip():
            out.append("")
            blank = True
            continue

        indent = len(line) - len(line.lstrip())
        item = ITEM.match(line)
        opened = bool(stack)
        # 항목 바로 아래의 이어지는 줄은 들여쓰지 않아도 그 항목의 문장입니다.
        lazy = opened and not blank and not item and not FENCE.match(line) and not re.match(r"\s*(#|\||>)", line)
        if not lazy:
            while stack and indent < stack[-1][1]:
                stack.pop()
        depth = len(stack)
        text = line.strip()
        if blank:
            block = depth

        if match := FENCE.match(line):
            if not blank:
                out.append("")
            fence = (match[1], indent, depth * 4)
            out.append(" " * depth * 4 + text)
        elif item:
            if not blank and not opened:
                out.append("")  # 문단 바로 다음의 목록
            numbered = item[2][0].isdigit()
            if opened and kinds.get(depth, numbered) != numbered:
                out += ["", " " * depth * 4 + "<!-- -->", ""]  # 글머리표와 번호는 다른 목록
                block = depth
            elif not blank and depth < block:
                out.append("")  # 들여쓴 블록에 얕은 항목이 붙으면 하위 항목으로 읽힙니다
                block = depth
            kinds = {d: k for d, k in kinds.items() if d < depth} | {depth: numbered}
            out.append(" " * depth * 4 + item[2].replace(")", ".") + " " + inline(line[item.end():]))
            stack.append((indent, item.end()))
        else:
            if opened and not depth and not blank:
                out.append("")
            extra = 0 if stack or lazy else indent
            out.append(" " * (depth * 4 + extra) + inline(text))
        blank = False
    return out


def link(text, uri, source, config, files):
    base = posixpath.dirname(source)

    def target(path):
        """저장소 경로 → 위키 문서면 상대 링크, 아니면 GitHub 주소. 없는 경로면 None."""
        for page_uri, original in EXTERNAL.items():
            if path == original:
                break
        else:
            page_uri = path[5:] if path.startswith("docs/") else None
        if page_uri and files.get_file_from_path(page_uri):
            return quote(posixpath.relpath(page_uri, posixpath.dirname(uri) or "."), safe="/")
        if (ROOT / path).exists():
            kind = "tree" if (ROOT / path).is_dir() else "blob"
            return f"{config.repo_url}/{kind}/master/{quote(path)}"
        return None

    def relink(match):
        url = match[2] or match[3]
        if re.match(r"[a-z]+:|#", url):
            return match[0]
        path, _, anchor = url.partition("#")
        found = target(posixpath.normpath(posixpath.join(base, unquote(path))))
        return f"{match[1]}{found}{'#' + anchor if anchor else ''}{match[4]}" if found else match[0]

    def autolink(match):
        before = text[:match.start()]
        inside = before.rfind("[") > before.rfind("]")
        path = match[2].strip()
        if inside or path == source or not re.fullmatch(r"(docs|engine)/.+\.md", path):
            return match[0]
        found = target(path)
        return f"[{match[0]}]({found})" if found else match[0]

    if uri == "README.md":
        text = NAMED.sub(lambda m: f"[{titles.get(m[1], m[1])}]({m[1]})", text)

    # 코드 안의 글자는 링크로 보지 않도록 코드와 나머지를 나누어 처리합니다.
    result, last = [], 0
    text = LINK.sub(relink, text) if "`" not in text else relink_outside_code(text, relink)
    for match in CODE.finditer(text):
        result += [text[last:match.start()], autolink(match)]
        last = match.end()
    return "".join(result) + text[last:]


def relink_outside_code(text, relink):
    spans = [m.span() for m in CODE.finditer(text)]
    return LINK.sub(lambda m: m[0] if any(a <= m.start() < b for a, b in spans) else relink(m), text)
