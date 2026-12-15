import { afterEach, describe, expect, test } from "bun:test";
import { mkdtempSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import {
  formatSvgDiff,
  parseArgs,
  parseModel,
  render,
  runCli,
  wireLabel,
} from "./render.ts";
import {
  verifyBoardUart,
  verifyChimeBomConsistency,
  verifyMultiSheetJ8,
  verifyRepository,
  verifyRingGpioConfig,
  verifyWiringYaml,
} from "./verify.ts";

const REPO_ROOT = resolve(import.meta.dir, "../..");
const tempDirs: string[] = [];

function makeTempDir(): string {
  const dir = mkdtempSync(join(tmpdir(), "openchime-wiring-test-"));
  tempDirs.push(dir);
  return dir;
}

afterEach(() => {
  while (tempDirs.length > 0) {
    const dir = tempDirs.pop();
    if (dir) rmSync(dir, { recursive: true, force: true });
  }
});

describe("render.ts helpers", () => {
  test("wireLabel resolves numeric indices, numeric strings, and named labels", () => {
    const cable = {
      colors: ["RD", "BK"],
      wirelabels: ["5V_AMP", "GND_AMP"],
    };
    expect(wireLabel("test.yml", "W1", cable, 1)).toBe("W1 RD");
    expect(wireLabel("test.yml", "W1", cable, 2)).toBe("W1 BK");
    expect(wireLabel("test.yml", "W1", cable, "1")).toBe("W1 RD");
    expect(wireLabel("test.yml", "W1", cable, "2")).toBe("W1 BK");
    expect(wireLabel("test.yml", "W1", cable, "5V_AMP")).toBe("W1 RD");
    expect(wireLabel("test.yml", "W1", cable, "GND_AMP")).toBe("W1 BK");

    expect(() => wireLabel("test.yml", "W1", cable, 0)).toThrow("no wire 0");
    expect(() => wireLabel("test.yml", "W1", cable, "0")).toThrow("no wire 0");
    expect(() => wireLabel("test.yml", "W1", cable, 3)).toThrow("no wire 3");
    expect(() => wireLabel("test.yml", "W1", cable, 1.5)).toThrow(
      "no wire 1.5",
    );
    expect(() => wireLabel("test.yml", "W1", cable, "UNKNOWN")).toThrow(
      "no wire UNKNOWN",
    );
  });

  test("parseModel rejects null connector/cable mappings and handles numeric-string wires", () => {
    expect(() =>
      parseModel("connectors:\n  J8:\ncables: {}\nconnections: []\n", "a.yml"),
    ).toThrow("connector J8 must be a mapping");

    expect(() =>
      parseModel(
        "connectors:\n  J8:\n    pins: [1]\ncables:\n  W1:\nconnections: []\n",
        "a.yml",
      ),
    ).toThrow("cable W1 must be a mapping");

    const model = parseModel(
      `
connectors:
  J1:
    pins: [1, 2]
    pinlabels: [5V, GND]
  U1:
    pins: [VIN, GND]
cables:
  W1:
    colors: [RD, BK]
    wirelabels: [5V, GND]
connections:
  - - J1: [1, 2]
    - W1: ["1", "2"]
    - U1: [VIN, GND]
`,
      "valid.yml",
    );
    expect(model.wires).toHaveLength(2);
    expect(model.wires[0].label).toBe("W1 RD");
    expect(model.wires[1].label).toBe("W1 BK");
  });

  test("parseArgs and formatSvgDiff handle --check and report differences", () => {
    expect(parseArgs(["--check", "a.yml", "b.yml"])).toEqual({
      check: true,
      inputs: ["a.yml", "b.yml"],
    });
    expect(() => parseArgs(["--unknown", "a.yml"])).toThrow("unknown option");

    expect(formatSvgDiff("out.svg", "<svg/>\n", null)).toContain(
      "missing generated SVG",
    );
    const diff = formatSvgDiff("out.svg", "line1\nnew\n", "line1\nold\n");
    expect(diff).toContain("line 2");
    expect(diff).toContain("- actual:   old");
    expect(diff).toContain("+ expected: new");
  });

  test("runCli --check passes on up-to-date SVG and fails without modifying stale or missing SVG", async () => {
    const dir = makeTempDir();
    const ymlPath = join(dir, "sample.yml");
    const svgPath = join(dir, "sample.svg");
    writeFileSync(
      ymlPath,
      `
connectors:
  J1:
    pins: [1, 2]
    pinlabels: [5V, GND]
  U1:
    pins: [VIN, GND]
cables:
  W1:
    colors: [RD, BK]
    wirelabels: [5V, GND]
connections:
  - - J1: [1, 2]
    - W1: [1, 2]
    - U1: [VIN, GND]
`,
    );

    expect(await runCli(["--check", ymlPath])).toBe(1);

    const rendered = await render(ymlPath);
    writeFileSync(svgPath, rendered);
    expect(await runCli(["--check", ymlPath])).toBe(0);

    const staleContent = rendered.replace("W1 RD", "W1 STALE");
    writeFileSync(svgPath, staleContent);
    expect(await runCli(["--check", ymlPath])).toBe(1);
    expect(readFileSync(svgPath, "utf8")).toBe(staleContent);
  });
});

describe("verify.ts hardware and firmware checks", () => {
  test("repository passes all hardware and wiring checks", () => {
    expect(verifyRepository(REPO_ROOT)).toEqual([]);
  });

  test("catches pins/pinlabels length mismatch and unknown pin references", () => {
    const { errors } = verifyWiringYaml(
      `
connectors:
  J1:
    pins: [1, 2, 3]
    pinlabels: [A, B]
  U1:
    pins: [IN]
cables:
  W1:
    colors: [RD]
    wirelabels: [SIG]
connections:
  - - J1: [1]
    - W1: [1]
    - U1: [MISSING_PIN]
`,
      "bad.yml",
    );
    expect(
      errors.some((e) =>
        e.includes("pins.length (3) !== pinlabels.length (2)"),
      ),
    ).toBe(true);
    expect(errors.some((e) => e.includes("no unique pin MISSING_PIN"))).toBe(
      true,
    );
  });

  test("catches invalid Raspberry Pi J8 power/GPIO assignments and reserved EEPROM pins", () => {
    const { errors } = verifyWiringYaml(
      `
connectors:
  J8:
    type: Raspberry Pi GPIO
    pins: [4, 12, 27]
    pinlabels: [I2S_BCLK, 5V_AMP, EXTRA_SIG]
cables: {}
connections: []
`,
      "bad-j8.yml",
    );
    expect(errors.some((e) => e.includes("pin 4 is dedicated 5V"))).toBe(true);
    expect(
      errors.some((e) => e.includes("pin 12 (BCM GPIO18) is a GPIO pin")),
    ).toBe(true);
    expect(
      errors.some((e) =>
        e.includes("pin 27 (BCM GPIO0) is reserved HAT ID EEPROM"),
      ),
    ).toBe(true);
  });

  test("catches cross-sheet non-rail J8 GPIO collisions while allowing shared 3V3 rail", () => {
    const sheetA = verifyWiringYaml(
      `
connectors:
  J8:
    type: Raspberry Pi GPIO
    pins: [1, 12]
    pinlabels: [3V3, I2S_BCLK]
cables: {}
connections: []
`,
      "sheet-a.yml",
    );
    const sheetB = verifyWiringYaml(
      `
connectors:
  J8:
    type: Raspberry Pi GPIO
    pins: [1, 12]
    pinlabels: [3V3, BUTTON1]
cables: {}
connections: []
`,
      "sheet-b.yml",
    );
    const collisions = verifyMultiSheetJ8([...sheetA.j8Pins, ...sheetB.j8Pins]);
    expect(collisions).toHaveLength(1);
    expect(collisions[0]).toContain(
      "J8 pin 12 (BCM GPIO18) reused across multiple sheets",
    );
  });

  test("catches Ring wiring-io vs config.txt GPIO mismatch", () => {
    const wiringIo = readFileSync(
      resolve(REPO_ROOT, "hardware/ring/wiring-io.yml"),
      "utf8",
    );
    const badConfig = `
dtparam=i2c_arm=on
gpio=17,27,22=ip,pu
gpio=5,13=op,dh
`;
    const errors = verifyRingGpioConfig(wiringIo, badConfig);
    expect(errors.some((e) => e.includes("Ring button GPIO mismatch"))).toBe(
      true,
    );
    expect(errors.some((e) => e.includes("Ring relay GPIO mismatch"))).toBe(
      true,
    );
  });

  test("catches stale UART inittab for both Chime (disable-bt) and Ring (krnbt)", () => {
    const chimeConfig = `
enable_uart=1
dtoverlay=disable-bt
`;
    const staleChimeInittab = `
::respawn:/sbin/getty -L ttyS0 115200 vt100
`;
    const chimeErrors = verifyBoardUart(
      "chime",
      chimeConfig,
      staleChimeInittab,
      "ttyAMA0",
    );
    expect(
      chimeErrors.some((e) => e.includes("must run getty on ttyAMA0")),
    ).toBe(true);
    expect(
      chimeErrors.some((e) => e.includes("must not run getty on ttyS0")),
    ).toBe(true);

    const ringConfig = `
enable_uart=1
dtparam=krnbt=on
`;
    const badRingInittab = `
::respawn:/sbin/getty -L ttyAMA0 115200 vt100
`;
    const ringErrors = verifyBoardUart(
      "ring",
      ringConfig,
      badRingInittab,
      "ttyS0",
    );
    expect(ringErrors.some((e) => e.includes("must run getty on ttyS0"))).toBe(
      true,
    );
    expect(
      ringErrors.some((e) => e.includes("must not run getty on ttyAMA0")),
    ).toBe(true);
  });

  test("catches Chime BOM mismatch against wiring.yml", () => {
    const chimeWiring = readFileSync(
      resolve(REPO_ROOT, "hardware/chime/wiring.yml"),
      "utf8",
    );
    const staleBom = `
| Cable | Route | Conductors | Length each | Total conductor length |
| --- | --- | --- | --- | --- |
| W1 | J8 pins 4 and 6 to U1 VIN and GND | 2 × 24 AWG | 100 mm | 0.20 m |
| W2 | J8 to U1 I2S | 3 × 22 AWG | 150 mm | 0.45 m |
| W3 | U1 to SP1, twisted | 2 × 24 AWG | 100 mm | 0.20 m |
| W4 | U1 VIN to SD strap | 1 × 26 AWG | 20 mm | 0.02 m |

| Procurement allowance | Quantity |
| --- | --- |
| 24 AWG internal wire | 0.40 m cut; 0.48 m with 20% waste |
| 26 AWG internal wire | 0.32 m cut; 0.38 m with 20% waste |
`;
    const errors = verifyChimeBomConsistency(chimeWiring, staleBom);
    expect(errors.some((e) => e.includes("cable W2 gauge"))).toBe(true);
    expect(errors.some((e) => e.includes("cable W2 length"))).toBe(true);
    expect(errors.some((e) => e.includes("lists cable W4 not present"))).toBe(
      true,
    );
    expect(errors.some((e) => e.includes("26 AWG procurement cut total"))).toBe(
      true,
    );
  });
});
