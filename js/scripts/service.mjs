import { mkdirSync, readFileSync, writeFileSync } from "node:fs";

// ES modules use the same client without publishing globals or auto-connecting.
const source = readFileSync(new URL("../veservice.js", import.meta.url), "utf8");
const [header, client, browser] = source.split(/^\s*\/\/ (?:Client API|Browser entry)\s*$/m);
if (!client || !browser) throw new Error("Missing client or browser section in veservice.js");
const license = header.slice(0, header.indexOf("*/") + 2);
const module = license + "\n" + client.replace(/^  /gm, "").trim() + "\n\nexport { VeClient, connect };\n";
mkdirSync(new URL("../dist/", import.meta.url), {recursive: true});
writeFileSync(new URL("../dist/veservice.js", import.meta.url), module);
