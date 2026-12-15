import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const firmwareDir = path.resolve(__dirname, "..");
const repoRoot = path.resolve(firmwareDir, "..");
const checkOnly = process.argv.includes("--check");

const template = fs.readFileSync(path.join(__dirname, "template.html"), "utf8");
const style = fs.readFileSync(path.join(__dirname, "style.css"), "utf8");
const codec = fs.readFileSync(path.join(__dirname, "codec.js"), "utf8");
const transport = fs.readFileSync(path.join(__dirname, "transport.js"), "utf8");
const drop = fs.readFileSync(path.join(__dirname, "drop.js"), "utf8");
const app = fs.readFileSync(path.join(__dirname, "app.js"), "utf8");
const logo = "data:image/png;base64," + fs.readFileSync(path.join(__dirname, "logo.png")).toString("base64");

const combinedJs = [codec, transport, drop, app].join("\n\n");

const TARGETS = [
  {
    outPath: path.join(firmwareDir, "index.html"),
    webVersion: "2026-12-15-ext-v12.5-sec1",
    targetMode: "external",
  },
  {
    outPath: path.join(repoRoot, "index.html"),
    webVersion: "2026-12-15-ext-v12.5-sec1",
    targetMode: "external",
  },
  {
    outPath: path.join(firmwareDir, "data", "index.html"),
    webVersion: "2026-12-15-local-v12.5-sec1",
    targetMode: "local",
  },
];

function renderTarget({ webVersion, targetMode }) {
  return template
    .replace("__STYLE__", () => style)
    .replaceAll("__LOGO__", () => logo)
    .replace("__WEB_VERSION__", () => webVersion)
    .replace("__TARGET_MODE__", () => targetMode)
    .replace("__SCRIPT__", () => combinedJs);
}

let drifted = [];
for (const target of TARGETS) {
  const html = renderTarget(target);
  const rel = path.relative(repoRoot, target.outPath);
  if (checkOnly) {
    const existing = fs.existsSync(target.outPath) ? fs.readFileSync(target.outPath, "utf8") : null;
    const norm = (s) => (s === null ? null : s.replace(/\r\n/g, "\n"));
    if (norm(existing) !== norm(html)) {
      drifted.push(rel);
      console.error(`[check] DRIFT: ${rel}`);
    } else {
      console.log(`[check] OK: ${rel} (${(Buffer.byteLength(html, "utf8") / 1024).toFixed(1)} KB)`);
    }
  } else {
    fs.mkdirSync(path.dirname(target.outPath), { recursive: true });
    fs.writeFileSync(target.outPath, html, "utf8");
    console.log(`[build] ${rel} (${(Buffer.byteLength(html, "utf8") / 1024).toFixed(1)} KB)`);
  }
}

if (checkOnly && drifted.length > 0) {
  console.error(`[check] ${drifted.length} generated HTML file(s) out of sync: ${drifted.join(", ")}`);
  process.exit(1);
}
