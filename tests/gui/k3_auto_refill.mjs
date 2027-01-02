// Run from the repository root with Node.js and a Chromium-based browser:
// node tests/gui/k3_auto_refill.mjs /path/to/chromium
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { pathToFileURL } from "node:url";

// Run inside the device page's closure to exercise its own Vue runtime, Pinia
// store, LAN and cloud parsers, MultiExtruder component and Element Plus tooltip.
async function checkTooltip() {
    function check(condition, message) {
        if (!condition) throw new Error(message);
    }

    let materials = ["PETG", "PETG", "", "PLA"].map((type, id) => ({
        type, id, name: type, state: type ? 1 : 0, selected: id === 1 ? 1 : 0,
        color: type ? "#ffffff" : "", percent: type ? 100 : 0
    }));
    const slots = (...ids) => ids.map(materialId => ({ boxId: 1, materialId }));
    const petg = ["000003", "0ffffff", slots(0, 1), "PETG"];
    const pla = ["001001", "0ffffff", slots(3), "PLA"];
    const device = {
        model: "F039", address: "fixture", deviceType: 0, feedState: 0,
        boxConfig: { autoRefill: 1 }, boxsInfo: {},
        nozzleState: { selected: 2, nozzles: materials.map((_, i) => ({ id: i + 1, status: 0 })) }
    };
    useMainStore().data.printerList = [{ type: 0, list: [device] }];
    const printer = dataCenter.getPrinter("fixture");
    function report(same_material) {
        dataCenter.formatBoxsInfoData(printer, { boxsInfo: {
            materialBoxs: [{ id: 1, type: 0, materials }], same_material
        } });
    }

    DeviceInterface.ReqMultiNozzle = () => {};
    report([petg, pla]);
    app.mount("#app");
    const trigger = () => document.querySelector(".cfs-auto-trigger");
    check(trigger(), "Missing AUTO trigger");
    trigger().click();
    for (let i = 0; i < 50 && !document.querySelector(".cfs-auto-content-title"); i++)
        await new Promise(resolve => setTimeout(resolve, 20));
    check(document.querySelector(".cfs-auto-content-title"), "Tooltip did not open");

    async function expect(expected) {
        await Promise.resolve();
        const empty = document.querySelector(".cfs-auto-tip");
        const groups = [...document.querySelectorAll(".cfs-auto-tip-wrapper")];
        const actual = groups.map(group => [
            group.querySelector("span").textContent,
            ...[...group.querySelectorAll("svg text")].map(text => Number(text.textContent))
        ]);
        check(JSON.stringify(actual) === JSON.stringify(expected),
              "Expected " + JSON.stringify(expected) + ", got " + JSON.stringify(actual));
        check(Boolean(empty) === !expected.length, "Wrong empty state");
        const tooltip = document.querySelector(".cfs-auto-feed-tooltip");
        check(tooltip.scrollHeight <= tooltip.clientHeight + 1, "Content overflows the tooltip");
        check(getComputedStyle(trigger()).color === (expected.length ? "rgb(21, 192, 89)" : "rgb(153, 153, 153)"),
              "Wrong AUTO color");
    }

    await expect([["PETG", 1, 2]]);
    check(document.querySelector('.cfs-auto-tip-wrapper path[fill="#ffffff"]'), "Wrong LAN color");

    // Keep the same tooltip open. Two identical spools by themselves are insufficient.
    report([pla]);
    await expect([]);
    materials[2] = { ...materials[3], id: 2 };
    report([["", "0ffffff", slots(2, 3), "PLA"], petg]);
    await expect([["PLA", 3, 4], ["PETG", 1, 2]]);
    const otherBox = { boxId: 2, materialId: 3 };
    report([null, ["bad"], ["", "0ffffff", [...slots(2, 2, 9), otherBox], "PLA"], pla, petg]);
    await expect([["PETG", 1, 2]]);
    report([]);
    await expect([]);
    materials = materials.map((_, id) => ({ ...materials[0], id }));
    report([["", "0ffffff", slots(0, 2, 3), "PETG"]]);
    await expect([["PETG", 1, 3, 4]]);
    report([["", "0ffffff", slots(0, 1, 2, 3), "PETG"]]);
    await expect([["PETG", 1, 2, 3, 4]]);

    // Change only the cloud group membership, keeping port colors unchanged.
    printer.deviceType = 1;
    const portList = materials.map(({ type }, i) => ({
        cId: "T1" + "ABCD"[i], filamentType: type, filamentsColor: "#ffffff"
    }));
    function cloud(same_material) {
        dataCenter.setCFSFromCxCloud("fixture", { cfsList: [{ portList }], same_material });
    }
    cloud([["", "#ffffff", ["T1A", "1B"], "PETG"]]);
    await expect([["PETG", 1, 2]]);
    cloud([]);
    await expect([]);
    cloud([["", "#ffffff", ["T1C", "T1D"], "PETG"]]);
    await expect([["PETG", 3, 4]]);

    printer.boxConfig.autoRefill = 0;
    await Promise.resolve();
    check(!trigger(), "AUTO should hide when disabled");
    printer.boxConfig.autoRefill = 1;
    await Promise.resolve();
    check(trigger(), "AUTO should return when re-enabled");
}

const root = "resources/web/deviceMgr";
const index = readFileSync(join(root, "index.html"), "utf8");
const asset = index.match(/<script[^>]*src="([^"]+\.js)"/)?.[1];
assert.ok(asset, "Cannot find device page bundle");
const source = readFileSync(join(root, asset), "utf8");
const entry = 'app.mount("#app")';
assert.ok(source.includes("createApp(App)") && source.includes(entry), "Device page entry changed");
const script = source
    .replace("createApp(App)", 'createApp(MultiExtruder, { address: "fixture" })')
    .replace(entry, () => `(${checkTooltip})().then(
        () => document.title = "PASS",
        error => document.title = "FAIL: " + error.message
    )`);

const dir = mkdtempSync(join(tmpdir(), "k3-refill-"));
try {
    writeFileSync(join(dir, "test.js"), script);
    const page = join(dir, "index.html");
    writeFileSync(page, `<!doctype html><meta charset="utf-8">
        <meta http-equiv="Content-Security-Policy"
              content="connect-src 'none'; img-src data:; font-src 'none'; frame-src 'none'; media-src 'none'">
        <title>Not mounted</title>
        <div id="rooClassWrapper"><div id="app"></div></div>
        <script src="test.js"></script>`);
    const dom = execFileSync(process.argv[2] || "chromium", [
        "--headless", "--disable-gpu", "--log-level=3", "--no-first-run",
        "--no-default-browser-check", "--disable-background-networking",
        "--user-data-dir=" + join(dir, "profile"), "--virtual-time-budget=3000", "--dump-dom",
        pathToFileURL(page).href
    ], { encoding: "utf8", timeout: 30000, maxBuffer: 16 * 1024 * 1024 });
    assert.equal(dom.match(/<title>(.*?)<\/title>/)?.[1], "PASS");
    console.log("K3 automatic refill tooltip passed");
} finally {
    rmSync(dir, { recursive: true, force: true, maxRetries: 3 });
}
