import { z } from "zod";
import type { ToolDef } from "../registry.js";
import { entityHandle } from "../schema.js";
import { proxyTool } from "./proxy.js";

export const tools: ToolDef[] = [
  proxyTool({
    name: "get_ai_trace",
    category: "scene",
    description:
      "Read one AI agent's last decisions from its AiTrace component (the agent records only while it has AiTrace; add the component to trace it). Returns entityId, recorded (decisions since AiTrace was added) and records, oldest first, each with tick (the AI tick of the decision), enteredTick (the AI tick the chosen option started), program (the AiRegistry program id), previous and chosen (option indices in the program's option set; null when no option was active or none scored above 0), score (the chosen option's score), outcome (none, running, succeeded or failed: what the chosen task's tick returned), commandCount (orders the tasks issued in the decision) and commands (the first two: type, targetEntityId, argument). A state-tree agent records in its AiPathTrace component instead: the reply then holds pathRecorded and pathRecords, each with tick, program (the AiRegistry id, with bit 0x8000 set), result (running, succeeded or failed: the tree's result after the step), states (the active states from the root down, each {index, name, file}; name is the state's name in its program file, \"State <id>\" when it has none, null when the program is not found; file is the GUID of the program file of the state, which for a state of a file that a state runs (its \"program\") is that file, null when the program has no asset) and move (what changed the path in the decision: cause is transition, abortIf, utility, choice, completed, start or none; from and to are the states as {index, name, file} or null; transition is the index of the transition that fired, or null; trigger is condition, completion, timeout or event for a transition, else null; completedWith is succeeded or failed when a completion or an abortIf started the change, else null). A fired transition is always the cause. The names and the trigger come from the program as it is when the tool reads: after a program file reloads, older records can name the wrong states, and the reload changes the path without a record. In C++ the record's Move field is an AI::StateTreeMove (Cause, Source, Target, Transition as program indices, Result), and AiStateTreeProgram::StateNames holds the names. Refused with the fix when entityId is missing or the entity has neither AiTrace nor AiPathTrace.",
    schema: {
      entityId: entityHandle().describe("The agent entity; it must have an AiTrace or AiPathTrace component"),
      ticks: z.coerce.number().int().min(1).max(64).optional().describe("The newest decisions to return, 1 to 64 (default 64)"),
    },
  }),
];
