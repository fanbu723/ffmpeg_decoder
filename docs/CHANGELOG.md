# 版本记录（CHANGELOG）

本文件记录已发布的版本、对应提交与 tag，是版本号的唯一变更记录。
版本号来源：`src/py_ascend_decoder_bind.cpp` 的 `m.attr("__version__")`（当前仓库唯一的版本号落点），
两者必须一致。

## 版本口径

- 采用 SemVer：`MAJOR.MINOR.PATCH`。
- **默认只递增最小版本号（PATCH）**；未获得用户明确同意，不升 MINOR / MAJOR。
- 升级版本号单独一笔提交（`chore(release): 版本号升至 X.Y.Z`），
  随后在该提交上打附注 tag `vX.Y.Z` 并推送（`git push origin <branch> vX.Y.Z`）。
- 本文件在发版后补记（引用已存在的版本提交 hash，不与本文件自身提交互相引用）；
  每笔发版记录包含：版本、tag、提交 hash、日期、变更摘要。

## 发布检查表

1. 相关功能提交已入库且验证通过（构建 + 相关测试 + `git diff --check`）。
2. 修改 `__version__`（默认 PATCH +1），提交 `chore(release): 版本号升至 X.Y.Z`。
3. 更新本文件对应条目（含提交 hash）。
4. `git tag -a vX.Y.Z -m "..."`，`git push origin <branch> vX.Y.Z`。

## 记录

| 版本 | tag | 提交 | 日期 | 摘要 |
|---|---|---|---|---|
| v2.1.1 | `v2.1.1` | `da013bd` | 2026-12-31 | OPT-118 `py_videodec` BGR 降拷贝 + 可选 OpenCV NV12→BGR 快路径；`decode_frame` 整帧拷贝移出 GIL；新增 `nvr-verify-stage-a` 源端/NVR 阶段 A 基线取证 skill |
| v2.1.0 及更早 | 无 tag | — | — | 仓库早期历史未打 tag；版本号基线为 `__version__ = "2.1.0"`，自 v2.1.1 起建立 tag 与版本记录 |
