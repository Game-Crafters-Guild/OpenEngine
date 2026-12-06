// The node executable that build-sea.mjs injects the CLI into.

import { execFileSync } from "node:child_process";
import fs from "node:fs";

// Mach-O universal (fat) header magic numbers, read big-endian at offset 0.
const kFatMagic = 0xcafebabe;
const kFatMagic64 = 0xcafebabf;

// lipo's name for the slice that runs on this machine, by process.arch.
const kLipoArchByNodeArch = { arm64: "arm64", x64: "x86_64" };

function isUniversalMachO(file) {
  const fd = fs.openSync(file, "r");
  try {
    const header = Buffer.alloc(4);
    if (fs.readSync(fd, header, 0, header.length, 0) < header.length) return false;
    const magic = header.readUInt32BE(0);
    return magic === kFatMagic || magic === kFatMagic64;
  } finally {
    fs.closeSync(fd);
  }
}

/**
 * Copies the node executable at `source` to `dest` for SEA injection.
 * A universal Mach-O (the nodejs.org macOS installer ships one) keeps only this
 * machine's slice: postject finds the SEA fuse once per slice and refuses the file.
 */
export function copyNodeExecutable(source, dest) {
  if (process.platform === "darwin" && isUniversalMachO(source)) {
    const arch = kLipoArchByNodeArch[process.arch];
    if (!arch) throw new Error(`no lipo architecture is known for process.arch '${process.arch}'`);
    execFileSync("lipo", [source, "-thin", arch, "-output", dest], { stdio: "inherit" });
    return;
  }
  fs.copyFileSync(source, dest);
}

// A node with a shared libnode (Homebrew's) is a small launcher: the runtime and the
// SEA fuse are in libnode, so a copy of the launcher cannot become a single executable.
export function sharedLibnodeRefusal(execPath, config) {
  if (!config.variables.node_shared) return "";
  return `${execPath} uses a shared libnode, which cannot build a single executable. ` +
    "Install node from https://nodejs.org and configure with -DGE_NODE_EXECUTABLE=<that node>.";
}
