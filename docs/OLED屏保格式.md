# OLED 自定义屏保

在设备网页的「屏幕」页点击「规则示例」，下载并解压 `oled-examples.zip`。压缩包内含逐帧动画 `frames-demo.oled` 和自定义规则 `life-rule.oled`。导入时选择解压后的 `.oled` 文件，也可以编辑后按 UTF-8 纯文本保存再导入。设备最多保存 32 个导入项。

所有文件使用以下顺序开头。名称最多占 64 个 UTF-8 字节，文件头须位于前 255 字节内。可添加空行和以 `#` 开头的注释。行尾可用 LF 或 CRLF。

```text
LD-OLED 1
name = 我的屏保
type = frames
```

## 逐帧动画

在文件头后写 1 至 60 个 `frame = 毫秒,Base64` 行。每帧时长为 84 至 5000 毫秒，动画自动循环。文件大小上限为 96 KiB。

每帧是 128×64 黑白位图，编码前正好 1024 字节。使用标准带填充的 Base64。左上角坐标为 `(0, 0)`。要点亮第 `(x, y)` 个像素，在字节 `x + (y // 8) * 128` 中置位 `1 << (y % 8)`。用这个 Python 例子生成单帧文件，随后可以添加其他帧。

```python
from base64 import b64encode
from pathlib import Path

bitmap = bytearray(1024)
for y in range(26, 38):
    for x in range(58, 70):
        bitmap[x + (y // 8) * 128] |= 1 << (y % 8)

pixels = b64encode(bitmap).decode("ascii")
Path("square.oled").write_text(
    f"LD-OLED 1\nname = 像素方块\ntype = frames\nframe = 250,{pixels}\n",
    encoding="utf-8",
)
```

## 自定义规则

```text
LD-OLED 1
name = 像素涟漪
type = rule
size = 32x16
fps = 8
edge = dead
seed = 0
init = x == width / 2 && y == height / 2
next = x == width / 2 && y == height / 2 ? frame % 8 == 0 : countNeighbors(1) == 1 && state == 0
draw = state == 1
```

- `size` 选择 `32x16` 或 `64x32`。每格分别占 4×4 或 2×2 像素。
- `fps` 为 1 至 10。 `edge = dead` 让边界外的格子视为 0，`edge = wrap` 让两侧相接。 `seed` 为 0 至 32767。
- `init` 对清空的网格初始化。之后每帧用 `next` 从上一代计算下一代。两者的结果限制在 0 至 3，计算整代后一起更新。
- `draw` 读取已更新的网格。表达式结果非 0 时点亮这个格子。 `frame` 从 0 开始并在 32767 后回到 0。 `level` 是 0 至 255 的音频强度。
- 可读 `x`、`y`、`width`、`height`、`frame`、`state` 和 `level`。 `cell(dx, dy)` 读取相对坐标，偏移为 -8 至 8 的整数字面量。 `countNeighbors(1)` 统计周围八格中状态为 1 的数量，参数可为字面量 0 至 3。 `random(salt)` 根据坐标、帧、种子和输入的整数返回 0 至 255。
- 支持括号、`+ - * / %`、`< <= > >= == !=`、`! && ||` 和 `条件 ? 值1 : 值2`。整数运算饱和到 -32768 至 32767，除法向零取整，除数或模数为 0 时结果为 0。
- 规则文件最多 8 KiB。每个表达式最多 768 字节，复杂规则可能超过每帧计算预算，可改用 32×16 或减少表达式分支。
