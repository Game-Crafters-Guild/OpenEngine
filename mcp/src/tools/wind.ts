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
      "Sample the scene wind at world points: what a script's Wind.SampleMean and Wind.SampleNow return there, from the wind query of the current frame. Each sample reports `mean` (the steady wind, meters per second in world axes), `meanSpeed`, `gustiness` (0 to 1, the share of the speed that rises and falls), `now` (the steady wind with the gust of this moment) and `nowSpeed`. The reply's `wind` names the wind that answered: `frame` (`flat`, or `planet` when the scene has a planet terrain, where the wind follows the surface and is 0 at the poles), the direction it blows toward in degrees (0 is +X, 90 is +Z), its speed, gustiness, gust size, gust seed and its layers by height. A scene without a SceneWind component has the default wind: 8 m/s toward 30 degrees.",
    schema: {
      points: windPointList().describe("World points as [[x, y, z], ...] in meters (max 4096)"),
    },
  }),
];
