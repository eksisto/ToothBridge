---
name: commit-to-pr
description: 将某个 commit 单独摘出、整理成可发 PR 的独立分支时必须使用。适用于 fork + upstream 工作流下"dev 等集成分支领先多个 commit，只需把其中一个 commit 发成 PR"的场景。用户给出 commit hash 并说"把这个 commit 提交 PR"、"给这个 commit 开个 PR"、"单独提交这个 commit"、"cherry-pick 发 PR"时触发。只负责本地分支准备与校验，默认不推送、不开 PR。
---

# Commit → PR（单 commit 摘出发 PR）

## 目标与边界

把指定的一个 commit 整理成「干净基底 + 单个 commit」的独立分支，校验补丁一致性与功能独立性，然后交还用户推送和开 PR。

**默认不 push、不开 PR**——本仓库的推送和 PR 操作由用户完成，你负责到「分支就绪、验证通过」为止；用户明确要求推送时才推送。

## 为什么不能直接推集成分支

dev 这类集成分支往往领先基底多个 commit，直接推它会把无关 commit 一起带进 PR。正确做法是摘出目标 commit，放到 PR 基底（通常是 upstream/main 或 main）之上。

## 流程

### 1. 确认 commit 位置与仓库拓扑

```bash
git log --oneline -5          # 确认目标 commit 与当前 HEAD
git remote -v                 # 区分 fork（origin）与 upstream
git branch -a -v              # 找既有 PR 分支模式
git log --oneline main..dev   # 集成分支领先了几个 commit
```

重点看既有 `pr-*` 分支的构造：base 是谁、上面有几个 commit、怎么命名的。沿用已有约定，不要发明新流程。没有先例时，命名取 `pr-<短名>`，从 commit 主题提炼。

### 2. 建分支并 cherry-pick

```bash
git checkout -b pr-<短名> <基底>   # 基底通常是 main（= upstream/main）
git cherry-pick <commit>
```

cherry-pick 保留原提交信息、作者与日期，不要重写。未跟踪文件不影响切分支，但注意别把它们带进提交。

### 3. 校验补丁一致性

```bash
git show <原commit> | git patch-id --stable
git show HEAD       | git patch-id --stable
```

两个 patch-id 必须一致；不一致说明补丁在搬运中被改动，停下来排查，不要继续。

### 4. 验证功能独立性（必做）

目标 commit 的父链上可能有不会进 PR 的 commit。cherry-pick 报告"自动合并成功"只说明文本能合并，**不代表语义成立**——它可能引用了只有父 commit 才引入的符号、配置或测试。

在新分支上（即不包含父链 commit 的状态下）跑项目现成的验证：

- 有 typecheck 就跑 typecheck；
- 目标 commit 新增或触及的测试，用项目的测试运行器跑一遍（测试脚本没写进 package.json scripts 时，直接找 node_modules/.bin 里的运行器，如 vitest）。

若验证失败，说明该 commit 无法脱离父链独立成 PR。向用户报告依赖关系，由用户决定改用堆叠 PR（新分支基于前置 PR 的分支）还是等前置 PR 合并后再发。不要自行合并父 commit 进 PR。

### 5. 恢复工作区

```bash
git checkout <原分支>
```

用户的工作区状态是你借用的，用完还回去，并确认 `git status` 与开工前一致。

### 6. 交接

最终回复里给出两条信息：

1. 推送命令：`git push -u origin pr-<短名>`；
2. 开 PR 的入口：按 PR 目标给出对应方式——提到自己的仓库用 `https://github.com/<user>/<repo>/compare/main...pr-<短名>`；提到 upstream 在 upstream 仓库的 compare 页选择 fork 分支。

## 已知的坑

- **upstream fetch 失败（HTTPS 无凭证）**：无法确认前置 PR 是否已合并进上游。交接时提醒用户：若上游已合并前置 PR，先 `git fetch upstream && git rebase upstream/main pr-<短名>` 再开 PR。
- **合并顺序冲突**：如果补丁在原父链和新基底上都能干净应用，相关 PR 无论谁先合并都不会冲突；验证阶段可顺手确认这一点并告知用户。
- **基底判断**：PR 基底是「PR 将要合并进去的分支」，不是当前开发分支。fork 工作流下通常是 upstream/main，本地 main 往往就是它的镜像；本地 ref 可能过期，fetch 失败时按上面第一条处理。
