"""外部检查工具的统一运行环境。"""

from __future__ import annotations

import os


def c_locale_env() -> dict[str, str]:
    """固定 C locale 的运行环境。

    binutils、git 等工具按 LANG/LC_ALL 翻译表头与错误文本，而发布门禁按英文标签
    解析输出、并把 stderr 文本作为判据。宿主为中文等非 C locale 时，同一份合法
    产物会被判成架构不符或匹配失败，因此解析工具输出的调用必须固定 C locale。
    """

    return {**os.environ, "LC_ALL": "C"}
