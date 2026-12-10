# AGENTS.md

## 注释
- 跟随现有文件：中文短句，只解释“为什么”，不复述代码。
- 文件头最多 3 行；函数注释单行；不写大段设计说明。

## 提交
- 一个提交一件事；提交前 `make -j` 和相关测试通过。
- 标题 `type: subject`（英文祈使句，≤ 72 字符）；type 用 feat/fix/refactor/perf/build/docs/chore/test。
- 正文最多 3 条短 bullet，没有就不写。

## 构建与测试
- `make -j` / `make debug` / `make nojemalloc`
- `make list-unit` / `make repl-unit` / `make repl-table-unit`
- `python3 test/test_list_persist.py ./kvstore`

## 分支
- 功能/重构走分支，测试通过后合入 master；文档、注释类小改可直接提交 master。
