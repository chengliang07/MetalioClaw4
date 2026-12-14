#!/usr/bin/env python3
"""720x720 屏幕布局静态检查（无设备也能发现重叠/出屏）。

用法：
    python scripts/ui_lint.py main/display/screen/plan_screen/plan_screen.cc ...

检查两类问题：
1) 元素超出可视区（x 或 y 越界，含 720 边界与安全边距）
2) 同一屏内两个按钮/卡片矩形相交

只做启发式解析：识别 MakeButton/MakeKey/MakeFilterButton(..., x, y, w, h)、
lv_obj_set_pos(obj, x, y) + lv_obj_set_size(obj, w, h) 配对，以及常见容器偏移。
"""
import re
import sys

PANEL = 720
SAFE_TOP = 88
SAFE_BOTTOM = 696
SAFE_LEFT = 20
SAFE_RIGHT = 700

# 容器名 -> 屏幕偏移（与源码保持一致）
CONTAINER_OFFSETS = {
    "list_page": (0, 108),
    "detail_page": (0, 108),
    "edit_overlay": (0, 0),
    "kb_overlay": (0, 0),
    "confirm": (0, 0),
    "panel": (0, 0),   # 弹窗里的卡片，位置由 lv_obj_center 决定，跳过
}

MAKE_BUTTON_RE = re.compile(
    r"(?:(\w+\.\w+)\s*=\s*)?"
    r"Make(?:Button|Key|FilterButton|HeaderButton)\(\s*([A-Za-z_0-9>\.]+)\s*,\s*"
    r"(-?\d+)\s*,\s*(-?\d+)\s*,\s*(-?\d+)\s*,\s*(-?\d+)", re.S)
POS_RE = re.compile(r"lv_obj_set_pos\(\s*([A-Za-z_0-9>\.]+)\s*,\s*(-?\d+)\s*,\s*(-?\d+)\s*\)")
SIZE_RE = re.compile(r"lv_obj_set_size\(\s*([A-Za-z_0-9>\.]+)\s*,\s*(-?\d+)\s*,\s*(-?\d+)\s*\)")
CREATED_RE = re.compile(r"lv_(?:button|obj|image|label)_create\(\s*([A-Za-z_0-9>\.]+)\s*\)")


def offset_for(parent):
    for key, off in CONTAINER_OFFSETS.items():
        if key in parent:
            return off
    return (0, 0)


# 同一时刻不会同时出现的元素（按状态互斥），重叠检查时跳过
STATE_EXCLUSIVE = ("say_btn", "cancel", "replay", "type_btn", "upload_btn",
                   "record_btn", "level_bar", "rec_time", "list_page",
                   "detail_page", "list", "kb_overlay", "edit_overlay",
                   "confirm", "panel", "edit_text", "box", "btn@panel")


def group_of(parent):
    if "detail_page" in parent:
        return "detail"
    if "list_page" in parent:
        return "list"
    if "panel" in parent or "overlay" in parent:
        return "popup"
    return "screen"


def rects_from(text):
    rects = []
    for m in MAKE_BUTTON_RE.finditer(text):
        name = m.group(1) or f"btn@{m.group(2)}"
        parent, x, y, w, h = m.group(2), *map(int, m.groups()[2:])
        ox, oy = offset_for(parent)
        rects.append((name, ox + x, oy + y, w, h, group_of(parent)))
    # set_pos / set_size 配对（按对象名）
    poses = {}
    for m in POS_RE.finditer(text):
        poses[m.group(1)] = (int(m.group(2)), int(m.group(3)))
    sizes = {}
    for m in SIZE_RE.finditer(text):
        sizes[m.group(1)] = (int(m.group(2)), int(m.group(3)))
    skip = ("overlay", "screen", "_page", "circle", "text", "del", "dot",
            "tick", "tag", "label", "meta", "title", "bar", "ta", "value")
    for name, (x, y) in poses.items():
        if any(s in name for s in skip):
            continue
        if name not in sizes:
            continue
        w, h = sizes[name]
        if w >= PANEL or h >= PANEL:
            continue
        rects.append((name, x, y, w, h, group_of(name)))
    return rects


def overlap(a, b):
    ax, ay, aw, ah = a
    bx, by, bw, bh = b
    return not (ax + aw <= bx or bx + bw <= ax or ay + ah <= by or by + bh <= ay)


def check(path):
    text = open(path, encoding="utf-8").read()
    rects = rects_from(text)
    problems = []
    for name, x, y, w, h, _group in rects:
        if x < SAFE_LEFT - 4 or x + w > SAFE_RIGHT + 4:
            problems.append(f"[越界-左右] {name}: x={x} 右={x + w}")
        if y + h > PANEL:
            problems.append(f"[越界-出屏] {name}: y={y} 底={y + h}")
        elif y + h > SAFE_BOTTOM + 8:
            problems.append(f"[过底] {name}: 底={y + h}（安全线 {SAFE_BOTTOM}）")
    for i in range(len(rects)):
        for j in range(i + 1, len(rects)):
            a, b = rects[i], rects[j]
            if a[5] != b[5]:
                continue  # 不同容器互不遮挡
            if any(s in a[0] for s in STATE_EXCLUSIVE) or any(
                    s in b[0] for s in STATE_EXCLUSIVE):
                continue  # 状态互斥，不算冲突
            if overlap(a[1:5], b[1:5]):
                problems.append(
                    f"[重叠] {a[0]}({a[1]},{a[2]},{a[3]}x{a[4]}) "
                    f" / {b[0]}({b[1]},{b[2]},{b[3]}x{b[4]})")
    return rects, problems


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    bad = 0
    for path in sys.argv[1:]:
        rects, problems = check(path)
        print(f"=== {path}  （解析到 {len(rects)} 个矩形）")
        for p in problems:
            print("   ", p.encode("utf-8", "replace").decode("utf-8", "replace"))
        if not problems:
            print("    OK：无越界/重叠")
        bad += len(problems)
    print(f"\n合计问题：{bad}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
