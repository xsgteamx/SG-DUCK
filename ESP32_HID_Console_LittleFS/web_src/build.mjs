import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const rootDir = path.resolve(__dirname, "..");

const template = fs.readFileSync(path.join(__dirname, "template.html"), "utf8");
const style = fs.readFileSync(path.join(__dirname, "style.css"), "utf8");
const codec = fs.readFileSync(path.join(__dirname, "codec.js"), "utf8");
const transport = fs.readFileSync(path.join(__dirname, "transport.js"), "utf8");
const drop = fs.readFileSync(path.join(__dirname, "drop.js"), "utf8");
const app = fs.readFileSync(path.join(__dirname, "app.js"), "utf8");
const logo = "data:image/png;base64," + fs.readFileSync(path.join(__dirname, "logo.png")).toString("base64");

const combinedJs = [codec, transport, drop, app].join("\n\n");

function buildTarget({ outPath, webVersion, targetMode }) {
  const html = template
    .replace("__STYLE__", () => style)
    .replaceAll("__LOGO__", () => logo)
    .replace("__WEB_VERSION__", () => webVersion)
    .replace("__TARGET_MODE__", () => targetMode)
    .replace("__SCRIPT__", () => combinedJs);

  fs.mkdirSync(path.dirname(outPath), { recursive: true });
  fs.writeFileSync(outPath, html, "utf8");
  console.log(`[build] ${path.relative(rootDir, outPath)} (${(Buffer.byteLength(html, "utf8") / 1024).toFixed(1)} KB)`);
}

buildTarget({
  outPath: path.join(rootDir, "index.html"),
  webVersion: "2026-12-15-ext-v12.5",
  targetMode: "external"
});

buildTarget({
  outPath: path.join(rootDir, "..", "index.html"),
  webVersion: "2026-12-15-ext-v12.5",
  targetMode: "external"
});

buildTarget({
  outPath: path.join(rootDir, "data", "index.html"),
  webVersion: "2026-12-15-local-v12.5",
  targetMode: "local"
});
