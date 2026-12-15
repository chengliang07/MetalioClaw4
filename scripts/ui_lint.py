#!/usr/bin/env python3
"""720x720 屏幕布局静态检查（无设备也能发现重叠/出屏）。

用法：
    python scripts/ui_lint.py main/display/screen/plan_screen/plan_screen.cc ...
    python scripts/ui_lint.py --all

检查项：
1) 安全区越界：内容区 x∈[24,696]、y∈[24,696]；顶栏（y+h<=96）按 AGENTS 顶栏规则
   x∈[20,700] 放宽（返回键 (20,18,64,64)、右上动作按钮右边缘 700）；任何元素
   底边不得超过 696；同时检查 0..720 硬边界（出屏）。
2) 同一屏/同一容器组内两个元素矩形相交（状态互斥白名单内的组合跳过，并输出
   实际跳过的对数）。
3) 解析到 0 个矩形视为失败（避免“没解析到 = OK”的假绿）。

启发式解析：识别 MakeButton/MakeKey/MakeFilterButton/MakeHeaderButton(..., x, y, w, h)、
lv_obj_set_pos/set_size 配对、lv_obj_set_x/y/width/height，以及常见
lv_obj_align（TOP_LEFT/TOP_MID/TOP_RIGHT/BOTTOM_*/LEFT_MID/CENTER/RIGHT_MID）
估算矩形。支持整数 constexpr 常量与简单四则运算（如 kPanelSize - 64）。
对齐/尺寸无法静态求值或不支持的形式（如 LV_SIZE_CONTENT、align_to、flex）会被
跳过，因此本工具是启发式补充，不替代真机验收。

退出码：0 = 全部通过；1 = 有问题 / 解析失败 / 参数错误（可用于 CI）。
"""
import ast
import os
import re
import sys

PANEL = 720
# 与 AGENTS.md 的 UI 布局规则保持一致：内容安全区 x∈[24,696]、y∈[24,696]。
SAFE_LEFT = 24
SAFE_RIGHT = 696
SAFE_TOP = 24
SAFE_BOTTOM = 696
# 顶栏豁免：返回键 (20,18,64,64)、右上动作按钮右边缘 700。顶栏元素底边 <=96
# （含 88px header 和宠物页 96px 蛋按钮）才按顶栏规则检查。
TOP_BAR_BOTTOM = 96
TOP_BAR_LEFT = 20
TOP_BAR_RIGHT = 700

# 容器名 -> 屏幕偏移（与源码保持一致；仅用于 MakeButton 这类直接给坐标的调用）
CONTAINER_OFFSETS = {
    "list_page": (0, 108),
    "detail_page": (0, 108),
    "edit_overlay": (0, 0),
    "kb_overlay": (0, 0),
    "confirm": (0, 0),
    "panel": (0, 0),   # 弹窗里的卡片，位置由 lv_obj_center 决定，跳过
}

# 不作为"可见矩形"参与重叠/越界检查的容器/文本类名字（沿用原规则）。
SKIP_NAME_TOKENS = (
    "overlay", "screen", "_page", "circle", "text", "del", "dot", "tick",
    "tag", "label", "meta", "title", "bar", "ta", "value",
)

# 状态互斥白名单：同一位置的不同阶段按钮/弹层不会同时出现。只有命中白名单的
# 对象对才跳过重叠检查，并统计真实跳过数量，避免旧的"子串随便跳过"漏报。
STATE_EXCLUSIVE_PATTERNS = tuple(re.compile(p) for p in (
    r"say_btn$",
    r"cancel(_btn)?$",
    r"replay(_btn)?$",
    r"type_btn$",
    r"upload_btn$",
    r"record_btn$",
    r"level_bar$",
    r"rec_time$",
    r"(^|\.)list(_page)?$",
    r"detail_page$",
    r"kb_overlay$",
    r"edit_overlay$",
    r"(^|\.)confirm$",
    r"panel$",              # 含 btn@panel
    r"(^|\.)edit_text$",
    r"(^|\.)box$",
    r"^btn@screen$",
))

SCREEN_ROOT_NAMES = {"screen", "scr", "s_screen", "s_ui.screen", "s_ui.scr"}

CONST_RE = re.compile(
    r"\b(?:static\s+)?constexpr\s+(?:const\s+)?"
    r"(?:int32_t|int16_t|uint32_t|uint16_t|int|unsigned|size_t|long)\s+"
    r"(\w+)\s*=\s*([^;]+);")
CREATE_RE = re.compile(
    r"\b([A-Za-z_]\w*(?:\.\w+)?)\s*=\s*(lv_\w+_create)\(\s*([A-Za-z_0-9>.]*)\s*\)")

CALL_NAMES = (
    "lv_obj_set_pos", "lv_obj_set_size", "lv_obj_set_x", "lv_obj_set_y",
    "lv_obj_set_width", "lv_obj_set_height", "lv_obj_align",
    "MakeButton", "MakeKey", "MakeFilterButton", "MakeHeaderButton",
)
CALL_RE = re.compile(r"\b(" + "|".join(CALL_NAMES) + r")\s*\(")

ALIGN_POS = {
    "LV_ALIGN_TOP_LEFT": ("left", "top"),
    "LV_ALIGN_TOP_MID": ("mid", "top"),
    "LV_ALIGN_TOP_RIGHT": ("right", "top"),
    "LV_ALIGN_BOTTOM_LEFT": ("left", "bottom"),
    "LV_ALIGN_BOTTOM_MID": ("mid", "bottom"),
    "LV_ALIGN_BOTTOM_RIGHT": ("right", "bottom"),
    "LV_ALIGN_LEFT_MID": ("left", "mid"),
    "LV_ALIGN_CENTER": ("mid", "mid"),
    "LV_ALIGN_RIGHT_MID": ("right", "mid"),
}


def offset_for(parent):
    for key, off in CONTAINER_OFFSETS.items():
        if key in parent:
            return off
    return (0, 0)


def group_of(name):
    if "detail_page" in name:
        return "detail"
    if "list_page" in name:
        return "list"
    if "panel" in name or "overlay" in name:
        return "popup"
    return "screen"


def strip_comments(text):
    """去掉 C/C++ 注释（保留字符串字面量与换行），避免注释里的括号干扰解析。"""
    out = []
    i = 0
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if ch in ('"', "'"):
            quote = ch
            out.append(ch)
            i += 1
            while i < n:
                c = text[i]
                out.append(c)
                i += 1
                if c == "\\" and i < n:
                    out.append(text[i])
                    i += 1
                elif c == quote:
                    break
            continue
        if ch == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                out.append(" ")
                i += 1
            continue
        if ch == "/" and nxt == "*":
            out.append("  ")
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                out.append("\n" if text[i] == "\n" else " ")
                i += 1
            if i < n:
                out.append("  ")
                i += 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _split_args(text, open_idx):
    """从 '(' 位置开始按顶层逗号切参数，返回 (args, close_idx)。"""
    args = []
    cur = []
    depth = 0
    i = open_idx
    n = len(text)
    while i < n:
        ch = text[i]
        if ch in ('"', "'"):
            quote = ch
            cur.append(ch)
            i += 1
            while i < n:
                c = text[i]
                cur.append(c)
                i += 1
                if c == "\\" and i < n:
                    cur.append(text[i])
                    i += 1
                elif c == quote:
                    break
            continue
        if ch == "(":
            depth += 1
            if depth > 1:
                cur.append(ch)
            i += 1
            continue
        if ch == ")":
            depth -= 1
            if depth == 0:
                args.append("".join(cur).strip())
                return args, i
            cur.append(ch)
            i += 1
            continue
        if ch == "," and depth == 1:
            args.append("".join(cur).strip())
            cur = []
            i += 1
            continue
        cur.append(ch)
        i += 1
    args.append("".join(cur).strip())
    return args, n - 1


def iter_calls(text):
    for m in CALL_RE.finditer(text):
        open_idx = m.end() - 1
        args, _ = _split_args(text, open_idx)
        yield m.group(1), args, m.start()


def _eval_node(node, env):
    if isinstance(node, ast.Constant):
        if isinstance(node.value, int) and not isinstance(node.value, bool):
            return node.value
        return None
    if isinstance(node, ast.Name):
        return env.get(node.id)
    if isinstance(node, ast.UnaryOp):
        val = _eval_node(node.operand, env)
        if val is None:
            return None
        if isinstance(node.op, ast.USub):
            return -val
        if isinstance(node.op, ast.UAdd):
            return val
        return None
    if isinstance(node, ast.BinOp):
        a = _eval_node(node.left, env)
        b = _eval_node(node.right, env)
        if a is None or b is None:
            return None
        if isinstance(node.op, ast.Add):
            return a + b
        if isinstance(node.op, ast.Sub):
            return a - b
        if isinstance(node.op, ast.Mult):
            return a * b
        if isinstance(node.op, (ast.Div, ast.FloorDiv)):
            if b == 0:
                return None
            return int(a / b)
        if isinstance(node.op, ast.Mod):
            if b == 0:
                return None
            return a % b
        return None
    return None


def eval_expr(expr, env):
    expr = (expr or "").strip()
    if not expr:
        return None
    # C++ 整数字面量后缀（如 16U / 24L）在 Python 里不合法，先去掉。
    expr = re.sub(r"\b(0[xX][0-9A-Fa-f]+|\d+)[uUlL]+\b", r"\1", expr)
    try:
        tree = ast.parse(expr, mode="eval")
    except (SyntaxError, ValueError):
        return None
    return _eval_node(tree.body, env)


def build_env(text):
    raw = {}
    for m in CONST_RE.finditer(text):
        raw.setdefault(m.group(1), m.group(2).strip())
    env = {}
    for _ in range(len(raw) + 2):
        progressed = False
        for name, expr in raw.items():
            if name in env:
                continue
            val = eval_expr(expr, env)
            if val is not None:
                env[name] = val
                progressed = True
        if not progressed:
            break
    return env


def aligned_pos(kind, x, y, w, h, px, py, pw, ph):
    spec = ALIGN_POS.get(kind)
    if spec is None:
        return None
    hx, vy = spec
    if hx == "left":
        rx = px + x
    elif hx == "right":
        rx = px + pw - w + x
    else:
        rx = px + (pw - w) // 2 + x
    if vy == "top":
        ry = py + y
    elif vy == "bottom":
        ry = py + ph - h + y
    else:
        ry = py + (ph - h) // 2 + y
    return rx, ry


def _skip_name(name):
    return any(tok in name for tok in SKIP_NAME_TOKENS)


def _lhs_for(text, start):
    prefix = text[max(0, start - 160):start]
    m = re.search(r"([A-Za-z_]\w*(?:\.\w+)?)\s*=\s*$", prefix)
    return m.group(1) if m else None


def parse(text):
    # 注释里的括号/常量/伪代码不应参与解析。
    text = strip_comments(text)
    env = build_env(text)
    parent_of = {}
    root_vars = set()
    for m in CREATE_RE.finditer(text):
        var, _ctor, parent = m.group(1), m.group(2), m.group(3).strip()
        if parent in ("", "nullptr", "NULL", "0"):
            root_vars.add(var)
        else:
            parent_of[var] = parent

    pos = {}
    size = {}          # name -> [w, h] (None = 未知)
    aligns = []        # (name, kind, x, y)
    make_rects = []

    def ensure_size(name):
        if name not in size:
            size[name] = [None, None]
        return size[name]

    for call, args, start in iter_calls(text):
        if call.startswith("Make"):
            if len(args) < 5:
                continue
            parent = args[0].strip()
            vals = [eval_expr(a, env) for a in args[1:5]]
            if any(v is None for v in vals):
                continue
            x, y, w, h = vals
            ox, oy = offset_for(parent)
            lhs = _lhs_for(text, start)
            name = lhs or f"btn@{parent}"
            make_rects.append((name, ox + x, oy + y, w, h, group_of(parent)))
            continue

        if call == "lv_obj_set_pos":
            if len(args) >= 3:
                x = eval_expr(args[1], env)
                y = eval_expr(args[2], env)
                if x is not None and y is not None:
                    pos[args[0].strip()] = (x, y)
        elif call == "lv_obj_set_size":
            if len(args) >= 3:
                w = eval_expr(args[1], env)
                h = eval_expr(args[2], env)
                if w is not None or h is not None:
                    dims = ensure_size(args[0].strip())
                    if w is not None:
                        dims[0] = w
                    if h is not None:
                        dims[1] = h
        elif call == "lv_obj_set_x":
            if len(args) >= 2:
                x = eval_expr(args[1], env)
                if x is not None:
                    name = args[0].strip()
                    _, y = pos.get(name, (None, None))
                    if y is not None:
                        pos[name] = (x, y)
        elif call == "lv_obj_set_y":
            if len(args) >= 2:
                y = eval_expr(args[1], env)
                if y is not None:
                    name = args[0].strip()
                    x, _ = pos.get(name, (None, None))
                    if x is not None:
                        pos[name] = (x, y)
        elif call == "lv_obj_set_width":
            if len(args) >= 2:
                w = eval_expr(args[1], env)
                if w is not None:
                    ensure_size(args[0].strip())[0] = w
        elif call == "lv_obj_set_height":
            if len(args) >= 2:
                h = eval_expr(args[1], env)
                if h is not None:
                    ensure_size(args[0].strip())[1] = h
        elif call == "lv_obj_align":
            if len(args) >= 4:
                kind = args[1].strip()
                x = eval_expr(args[2], env)
                y = eval_expr(args[3], env)
                if kind in ALIGN_POS and x is not None and y is not None:
                    aligns.append((args[0].strip(), kind, x, y))

    def is_top_level(parent):
        return parent is None or parent in SCREEN_ROOT_NAMES or parent in root_vars

    # 以 LVGL 语义解析绝对矩形：set_pos / align 都是相对父对象的，父对象若是
    # 顶层（screen/scr）则原点为 (0,0)，否则迭代累加父对象绝对坐标。父对象
    # 未知（如 tabview 动态创建的 tab、函数参数传入的容器）时沿用旧启发式，
    # 把坐标当屏幕坐标。
    abs_rects = {}   # name -> (x, y, w, h) absolute
    for _ in range(4):
        progressed = False
        for name, (x, y) in pos.items():
            if name in abs_rects:
                continue
            dims = size.get(name)
            if dims is None or dims[0] is None or dims[1] is None:
                continue
            w, h = dims
            parent = parent_of.get(name)
            if is_top_level(parent):
                ox, oy = 0, 0
            elif parent in abs_rects:
                ox, oy = abs_rects[parent][0], abs_rects[parent][1]
            else:
                ox, oy = 0, 0
            abs_rects[name] = (ox + x, oy + y, w, h)
            progressed = True
        for name, kind, x, y in aligns:
            if name in abs_rects:
                continue
            dims = size.get(name)
            if dims is None or dims[0] is None or dims[1] is None:
                continue
            w, h = dims
            parent = parent_of.get(name)
            if is_top_level(parent):
                px, py, pw, ph = 0, 0, PANEL, PANEL
            elif parent in abs_rects:
                px, py, pw, ph = abs_rects[parent]
            else:
                continue
            rx, ry = aligned_pos(kind, x, y, w, h, px, py, pw, ph)
            if rx is None:
                continue
            abs_rects[name] = (rx, ry, w, h)
            progressed = True
        if not progressed:
            break

    rects = []
    seen = set()

    def add_rect(rect):
        key = (rect[0], rect[1], rect[2], rect[3], rect[4], rect[5])
        if key not in seen:
            seen.add(key)
            rects.append(rect)

    for rect in make_rects:
        add_rect(rect)

    align_count = 0
    align_names = {a[0] for a in aligns}
    for name, (x, y, w, h) in abs_rects.items():
        parent = parent_of.get(name)
        # 父对象已解析且不是屏幕顶层：这是卡内/页内子控件，相对坐标不直接等同
        # 屏幕坐标，跳过。父对象未知（如 tabview 动态 tab、函数参数容器）时
        # 沿用旧启发式，按屏幕坐标处理。
        if parent is not None and parent in abs_rects and not is_top_level(parent):
            continue
        if _skip_name(name):
            continue
        if w >= PANEL or h >= PANEL:
            continue
        if name in align_names:
            align_count += 1
        add_rect((name, x, y, w, h, group_of(name)))

    # 顶对齐/底对齐但高度未知的对象（如 label 用 BOTTOM_MID 贴底）：
    # 底边 = 父对象底边 + y 偏移，无需知道高度即可验证底部安全线。
    align_edges = []
    for name, kind, x, y in aligns:
        if not kind.startswith("LV_ALIGN_BOTTOM_"):
            continue
        parent = parent_of.get(name)
        if is_top_level(parent):
            parent_bottom = PANEL
        else:
            continue  # 嵌套/未知父对象不做屏幕底部推断
        align_edges.append((name, kind, x, parent_bottom + y))
    return rects, align_edges, align_count, parent_of


def _whitelisted(a, b):
    return any(p.search(a) for p in STATE_EXCLUSIVE_PATTERNS) or any(
        p.search(b) for p in STATE_EXCLUSIVE_PATTERNS)


def _is_ancestor(anc, node, parent_of):
    seen = set()
    cur = parent_of.get(node)
    while cur is not None and cur not in seen:
        if cur == anc:
            return True
        seen.add(cur)
        cur = parent_of.get(cur)
    return False


def overlap(a, b):
    ax, ay, aw, ah = a
    bx, by, bw, bh = b
    return not (ax + aw <= bx or bx + bw <= ax or ay + ah <= by or by + bh <= ay)


def check(path):
    with open(path, encoding="utf-8") as f:
        text = f.read()
    rects, align_edges, align_count, parent_of = parse(text)
    problems = []

    if not rects:
        problems.append(
            "[解析失败] 未解析到任何矩形（0 个）——检查源码是否使用常量/"
            "align_to/flex/自定义 helper，或补充解析规则；不再视为 OK")
    else:
        for name, x, y, w, h, _group in rects:
            top_bar = (y + h) <= TOP_BAR_BOTTOM
            if x < 0 or x + w > PANEL or y < 0 or y + h > PANEL:
                problems.append(
                    f"[越界-出屏] {name}: x={x} 右={x + w} y={y} 底={y + h}（720x720）")
            if top_bar:
                if x < TOP_BAR_LEFT or x + w > TOP_BAR_RIGHT:
                    problems.append(
                        f"[越界-顶栏] {name}: x={x} 右={x + w}"
                        f"（顶栏允许 {TOP_BAR_LEFT}..{TOP_BAR_RIGHT}）")
            else:
                if x < SAFE_LEFT or x + w > SAFE_RIGHT:
                    problems.append(
                        f"[越界-左右] {name}: x={x} 右={x + w}"
                        f"（安全区 x∈[{SAFE_LEFT},{SAFE_RIGHT}]）")
                if y < SAFE_TOP:
                    problems.append(
                        f"[越界-顶部] {name}: y={y}（安全区 y∈[{SAFE_TOP},{SAFE_BOTTOM}]）")
            if y + h > SAFE_BOTTOM:
                problems.append(
                    f"[过底] {name}: 底={y + h}（安全线 {SAFE_BOTTOM}）")

    for name, _kind, _x, bottom in align_edges:
        if name in {r[0] for r in rects}:
            continue
        if bottom > SAFE_BOTTOM:
            problems.append(
                f"[过底-对齐] {name}: 底={bottom}（安全线 {SAFE_BOTTOM}）")

    skipped_pairs = 0
    for i in range(len(rects)):
        for j in range(i + 1, len(rects)):
            a, b = rects[i], rects[j]
            if a[5] != b[5]:
                continue  # 不同容器组互不遮挡
            if _is_ancestor(a[0], b[0], parent_of) or _is_ancestor(
                    b[0], a[0], parent_of):
                continue  # 父子容器/子控件天然覆盖，不算冲突
            if not overlap(a[1:5], b[1:5]):
                continue
            if _whitelisted(a[0], b[0]):
                skipped_pairs += 1
                continue
            problems.append(
                f"[重叠] {a[0]}({a[1]},{a[2]},{a[3]}x{a[4]}) "
                f" / {b[0]}({b[1]},{b[2]},{b[3]}x{b[4]})")

    stats = {
        "rects": len(rects),
        "align_rects": align_count,
        "align_edges": align_edges,
        "skipped_pairs": skipped_pairs,
    }
    return rects, problems, stats


def all_screen_files():
    root = os.path.join(os.path.dirname(os.path.dirname(
        os.path.abspath(__file__))), "main", "display", "screen")
    found = []
    for dirpath, _dirs, files in os.walk(root):
        for fn in sorted(files):
            if fn.endswith("_screen.cc"):
                found.append(os.path.join(dirpath, fn))
    return found


def main():
    args = sys.argv[1:]
    if args and args[0] in ("-h", "--help"):
        print(__doc__)
        return 0
    if args and args[0] == "--all":
        paths = all_screen_files()
    else:
        paths = args
    if not paths:
        print(__doc__)
        return 1

    bad = 0
    total_rects = 0
    for path in paths:
        if not os.path.isfile(path):
            print(f"=== {path}")
            print(f"    [错误] 文件不存在")
            bad += 1
            continue
        rects, problems, stats = check(path)
        total_rects += stats["rects"]
        bottoms = [r[2] + r[4] for r in rects]
        bottoms += [e[3] for e in stats["align_edges"]]
        max_bottom = max(bottoms) if bottoms else None
        lefts = [r[1] for r in rects]
        rights = [r[1] + r[3] for r in rects]
        cover = (
            f"矩形 {stats['rects']} 个（align 估算 {stats['align_rects']} 个），"
            f"状态互斥白名单跳过 {stats['skipped_pairs']} 对")
        print(f"=== {path}  （{cover}）")
        if max_bottom is not None:
            horiz = (f"；横向范围 {min(lefts)}..{max(rights)}"
                     if lefts else "")
            print(f"    最底边 {max_bottom}（安全线 {SAFE_BOTTOM}）{horiz}")
        for p in problems:
            print("   ", p)
        if not problems:
            print("    OK：无越界/重叠")
        bad += len(problems)

    print(f"\n合计：文件 {len(paths)} 个 / 解析矩形 {total_rects} 个 / 问题 {bad} 个")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
