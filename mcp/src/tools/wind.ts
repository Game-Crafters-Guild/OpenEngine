import { z } from "zod";
import type { ToolDef } from "../registry.js";
import { proxyTool } from "./proxy.js";

/** A world point list, `[[x, y, z], ...]` in meters. */
function windPointList() {
  return z.preprocess(
    (val) => {
      if (typeof val === "string") {
        try { return JSON.parse(val); } catch { return val; }
      }
      return val;
    },
    z.array(z.array(z.coerce.number()).length(3)),
  );
}

export const tools: ToolDef[] = [
  proxyTool({
    name: "sample_wind",
    category: "scene",
    description:
      "Sample the current Wind Volume field at world points, as Wind.SampleMean and Wind.SampleNow do. Each sample reports the steady velocity and speed (mean, meanSpeed) and the velocity and speed with gusts (now, nowSpeed), all in world meters per second. Gustiness is the speed-weighted share of gusts from 0 to 1. globalTravel is how far the air of all global volumes has moved at the point's height since the world started, in world meters; local zones do not change it. The reply's wind describes the base profile before overlays, including its frame (flat or planet), direction in degrees, speed, gust settings and height layers. The last full-weight global override supplies that profile. Otherwise the base is calm (0 m/s). Use the samples to see the effects of other global volumes and local zones.",
    schema: {
      points: windPointList().describe("World points as [[x, y, z], ...] in meters (max 4096)"),
    },
  }),
];
