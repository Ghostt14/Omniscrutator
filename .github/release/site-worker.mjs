// Prepare one self-contained module before authentication. Parsing the module
// checks its syntax and imports without loading dependencies or running it.
import { readFileSync } from "node:fs";
import { stripTypeScriptTypes } from "node:module";
import { SourceTextModule } from "node:vm";

const source = stripTypeScriptTypes(readFileSync(process.argv[2], "utf8"));
const worker = new SourceTextModule(source);
if (worker.dependencySpecifiers.length) {
  throw new Error("The site Worker must be a single module without imports.");
}
process.stdout.write(source);
