import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const rootDir = path.resolve(__dirname, "..");

const template = fs.readFileSync(path.join(__dirname, "template.html"), "utf8");
const style = fs.readFileSync(path.join(__dirname, "style.css"), "utf8");
const codec = fs.readFileSync(path.join(__dirname, "codec.js"), "utf8");
const transport = fs.readFileSync(path.join(__dirname, "transport.js"), "utf8");
const app = fs.readFileSync(path.join(__dirname, "app.js"), "utf8");
const logo = "data:image/png;base64," + fs.readFileSync(path.join(__dirname, "logo.png")).toString("base64");

const combinedJs = [codec, transport, app].join("\n\n");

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
  webVersion: "2026-12-12-ext-v11",
  targetMode: "external"
});

buildTarget({
  outPath: path.join(rootDir, "data", "index.html"),
  webVersion: "2026-12-12-local-v11",
  targetMode: "local"
});

// 若处于 Monorepo（存在上级 .github 目录），自动同步外部控制台到仓库根目录 index.html（供 GitHub Pages）
const monorepoRoot = path.resolve(rootDir, "..");
if (fs.existsSync(path.join(monorepoRoot, ".github"))) {
  buildTarget({
    outPath: path.join(monorepoRoot, "index.html"),
    webVersion: "2026-12-12-ext-v11",
    targetMode: "external"
  });
}
