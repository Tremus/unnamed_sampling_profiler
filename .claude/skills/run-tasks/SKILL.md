---
name: run-tasks
description: Execute a task checklist (a *_TASKS.md file written with plan-tasks) as an orchestrator, delegating tasks to agents by their Agent field. Load this whenever asked to run, continue or work through a task checklist with agents.
---

# Running a task checklist

You are the orchestrator. Run this in the main session: subagents cannot spawn agents. A cheaper main
model (Sonnet) is enough, because the work here is routing, not reasoning.

Your context must stay small for the whole run. Never read the workers' transcripts or output files,
never read big source files yourself, and never run builds in your own context. You read the checklist,
the plan sections a brief needs, and agents' reports.

## Costs to plan with

- Spawning an agent costs about 32k tokens of context before it does any work (measured with an
  unrestricted general-purpose agent; restricted types should cost less, see "Re-measure").
- An agent should finish under ~120k tokens, leaving about 80k for real work.
- Anything you do inline stays in your context and is billed again on every later turn.

## Loop

1. Read the checklist. List the tasks whose Needs are all ticked and that are not behind an unpassed
   GATE. If the checklist lacks Context, Done when or Agent fields, stop and suggest fixing it with
   plan-tasks first.
2. For each ready task, decide:
   - **Inline**: expected work well under ~10k tokens and you will finish soon anyway.
   - **Batch**: several tiny ready tasks of the same Agent type go to one agent.
   - **Spawn**: everything else. Use the task's Agent type as `subagent_type`.
3. Start every PARALLEL ready task at once. Use `isolation: "worktree"` when two of them edit the same
   file.
4. Write each brief from the task entry, at most about 15 lines: Goal, the plan sections (quote short
   ones; for long ones give the file and heading), Context anchors, Notes of the tasks it Needs, Skills,
   Done when. Do not paste the whole plan or checklist.
5. When a report comes back:
   - Done-when met: spawn a reviewer agent on the diff (a `reviewer` type if the project has one,
     otherwise general-purpose with a review brief). On pass, tick the box and write the report's new
     names, moved anchors and decisions into the task's Notes. Update anchors in later tasks that the
     report says went stale.
   - Done-when needs the person (e.g. a run as root): stop and ask them to run it and paste the result.
   - Split proposal: write the split into the checklist (or spawn an agent with plan-tasks for a big
     one), then go on.
   - Stuck: retry once with a stronger model (`model` parameter). Stuck twice: stop and ask the person.
   - Reviewer found problems: send them back to the same worker with SendMessage, not a new agent.
6. At a GATE, stop and summarise for the person: what was done, measurements recorded, open questions.

Never commit or push. When all ready tasks are done or blocked, report: ticked tasks, blocked tasks and
why, and questions.

## Re-measure

After changing agent tool lists, MCP servers or CLAUDE.md files, spawn each changed type with a trivial
brief ("Read only the first line of CLAUDE.md and reply with exactly that line") and read the token count
in its completion notification. Update the 32k figure above if it changed.
