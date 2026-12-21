---
name: plan-tasks
description: Write, split or repair a task checklist (a *_TASKS.md file) that agents will execute from a design plan. Load this whenever asked to turn a plan into tasks, write a checklist for agents, split a task, or fix a checklist's format.
---

# Writing task checklists for agents

A checklist turns a design plan into tasks that separate agents can do, each starting with fresh context.
Every agent pays about 32k tokens of startup before it reads its brief and should finish under ~120k,
so each task must be completable with ~80k tokens of reading, building and fixing. The checklist
carries the context between agents: an agent knows only its own task entry, the plan sections it cites,
and the Notes of tasks it depends on.

## File layout

1. Title, and a link to the plan. State that the plan wins if the two disagree.
2. "How to read this list": the meaning of PARALLEL, GATE, Needs, Agent and Notes (copy from an existing
   checklist if there is one).
3. Phases. Each phase keeps the build working and says whether behaviour changes.

## Task format

```
- [ ] **T7c. Widget uses the new draw path (§6).**
  Goal: one or two sentences on what changes.
  Context: plan §6 table; widget.c `widget_draw` (the old_draw_call); `NewDrawFn` in render.h.
  Skills: build.
  Done when: all targets build; widget looks unchanged; grep finds no old_draw_call in widget.c.
  Needs: T3. **PARALLEL** with T7a, T7b, T7d.
  Agent: general-purpose.
  Notes:
```

- **Context**: anchors are symbol names and unique strings that grep can find. A line number can follow
  as a hint (`foo.c ~437, foo_draw`), never on its own. Name the exact plan sections.
- **Done when**: a check the agent can run itself: a build, a grep, a test, a visual comparison it can
  perform. Every task has one. If a check needs something agents cannot do (e.g. run as root), say so
  and mark it for the person to run.
- **Needs**: task ids only. No cycles.
- **Agent**: one of the types in `.claude/agents/` if the project defines any, otherwise a built-in type
  (general-purpose, Explore, Plan). Pick the cheapest type that can do the task safely.
- **Notes**: left empty. The orchestrator fills it from the agent's report (new names, moved anchors,
  decisions) so later tasks can use it.
- **GATE**: a stop point where a person decides whether to continue.

## Sizing rules

Split a task when any of these hold:
- Its brief would not fit in about 15 lines.
- It needs several unrelated areas of code in mind at once (e.g. capture, storage and UI).
- It mixes design work with long build iteration. Make the compile-across-platforms part its own
  build-fix task.
- It is research. Make it a research task whose output is a report, then a separate implementation task.

Batch instead of splitting when tasks are tiny (expected work well under ~10k tokens), use the same agent
type and touch nearby code: mark them as one task with sub-items, e.g. "T1 + T5 + T10".

## Parallel work

- Before tasks that are PARALLEL against a shared interface (struct layouts, function signatures), add a
  task that writes that interface into the plan. The parallel tasks Need it.
- Two PARALLEL tasks that edit the same file: say so on both, so the orchestrator runs them in separate
  worktrees or one after the other.

## Project rules to repeat in tasks

- A task that changes a decision recorded in the spec or docs must update them.
- A task that changes a file format or public interface must say whether existing data stays compatible.
- Every task that changes code names the targets to build.

## Before handing the checklist over

Check: every task has Goal, Context, Done when, Needs and Agent; every Needs id exists; no cycles; every
PARALLEL group really is independent; every phase ends with a verify task.
