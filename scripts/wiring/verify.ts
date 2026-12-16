import { readFileSync, readdirSync } from "node:fs";
import { resolve } from "node:path";
import { parse } from "yaml";
import { entry, parseModel } from "./render.ts";

export type J8PinKind = "3V3" | "5V" | "GND" | "ID_EEPROM" | "GPIO";

export type J8PinSpec = {
  physical: number;
  kind: J8PinKind;
  bcm?: number;
};

// Canonical Raspberry Pi 40-pin J8 header (physical pin -> role / BCM GPIO).
export const RPI_J8_PINS: ReadonlyMap<number, J8PinSpec> = new Map<
  number,
  J8PinSpec
>([
  [1, { physical: 1, kind: "3V3" }],
  [2, { physical: 2, kind: "5V" }],
  [3, { physical: 3, kind: "GPIO", bcm: 2 }],
  [4, { physical: 4, kind: "5V" }],
  [5, { physical: 5, kind: "GPIO", bcm: 3 }],
  [6, { physical: 6, kind: "GND" }],
  [7, { physical: 7, kind: "GPIO", bcm: 4 }],
  [8, { physical: 8, kind: "GPIO", bcm: 14 }],
  [9, { physical: 9, kind: "GND" }],
  [10, { physical: 10, kind: "GPIO", bcm: 15 }],
  [11, { physical: 11, kind: "GPIO", bcm: 17 }],
  [12, { physical: 12, kind: "GPIO", bcm: 18 }],
  [13, { physical: 13, kind: "GPIO", bcm: 27 }],
  [14, { physical: 14, kind: "GND" }],
  [15, { physical: 15, kind: "GPIO", bcm: 22 }],
  [16, { physical: 16, kind: "GPIO", bcm: 23 }],
  [17, { physical: 17, kind: "3V3" }],
  [18, { physical: 18, kind: "GPIO", bcm: 24 }],
  [19, { physical: 19, kind: "GPIO", bcm: 10 }],
  [20, { physical: 20, kind: "GND" }],
  [21, { physical: 21, kind: "GPIO", bcm: 9 }],
  [22, { physical: 22, kind: "GPIO", bcm: 25 }],
  [23, { physical: 23, kind: "GPIO", bcm: 11 }],
  [24, { physical: 24, kind: "GPIO", bcm: 8 }],
  [25, { physical: 25, kind: "GND" }],
  [26, { physical: 26, kind: "GPIO", bcm: 7 }],
  [27, { physical: 27, kind: "ID_EEPROM", bcm: 0 }],
  [28, { physical: 28, kind: "ID_EEPROM", bcm: 1 }],
  [29, { physical: 29, kind: "GPIO", bcm: 5 }],
  [30, { physical: 30, kind: "GND" }],
  [31, { physical: 31, kind: "GPIO", bcm: 6 }],
  [32, { physical: 32, kind: "GPIO", bcm: 12 }],
  [33, { physical: 33, kind: "GPIO", bcm: 13 }],
  [34, { physical: 34, kind: "GND" }],
  [35, { physical: 35, kind: "GPIO", bcm: 19 }],
  [36, { physical: 36, kind: "GPIO", bcm: 16 }],
  [37, { physical: 37, kind: "GPIO", bcm: 26 }],
  [38, { physical: 38, kind: "GPIO", bcm: 20 }],
  [39, { physical: 39, kind: "GND" }],
  [40, { physical: 40, kind: "GPIO", bcm: 21 }],
]);

export type WiringDoc = {
  connectors?: Record<string, Record<string, unknown>>;
  cables?: Record<string, Record<string, unknown>>;
  connections?: unknown[];
};

export type CableScheduleRow = {
  id: string;
  conductors: number;
  gauge: string;
  lengthMm: number;
  totalMeters: number;
};

export type J8Usage = {
  sheet: string;
  physical: number;
  label: string;
  spec: J8PinSpec;
};

function isRailLabel(label: string, kind: "3V3" | "5V" | "GND"): boolean {
  if (kind === "3V3") return /^3V3($|_)/i.test(label);
  if (kind === "5V") return /^5V($|_)/i.test(label);
  return /^GND($|_)/i.test(label);
}

function looksLikeAnyRail(label: string): boolean {
  return (
    isRailLabel(label, "3V3") ||
    isRailLabel(label, "5V") ||
    isRailLabel(label, "GND")
  );
}

export function parseWiringDoc(source: string, path: string): WiringDoc {
  const doc = parse(source);
  if (!doc || typeof doc !== "object" || Array.isArray(doc)) {
    throw new Error(`${path}: expected a YAML mapping`);
  }
  return doc as WiringDoc;
}

export function verifyWiringYaml(
  source: string,
  path: string,
): { errors: string[]; j8Pins: J8Usage[] } {
  const errors: string[] = [];
  const j8Pins: J8Usage[] = [];

  let doc: WiringDoc;
  try {
    doc = parseWiringDoc(source, path);
  } catch (err) {
    return {
      errors: [err instanceof Error ? err.message : String(err)],
      j8Pins,
    };
  }

  try {
    parseModel(source, path);
  } catch (err) {
    errors.push(err instanceof Error ? err.message : String(err));
  }

  const connectors = doc.connectors ?? {};
  const cables = doc.cables ?? {};

  for (const [name, rawSpec] of Object.entries(connectors)) {
    if (!rawSpec || typeof rawSpec !== "object" || Array.isArray(rawSpec)) {
      errors.push(`${path}: connector ${name} must be a mapping`);
      continue;
    }
    const spec = rawSpec as Record<string, unknown>;
    const rawPins = spec.pins;
    const rawLabels = spec.pinlabels;
    const pincount = spec.pincount;

    const pins = Array.isArray(rawPins)
      ? rawPins.map(String)
      : pincount !== undefined
        ? Array.from({ length: Number(pincount) }, (_, i) => String(i + 1))
        : [];

    if (pins.length === 0) {
      errors.push(`${path}: connector ${name} declares no pins`);
    }

    const seenPins = new Set<string>();
    for (const pin of pins) {
      if (seenPins.has(pin)) {
        errors.push(`${path}: connector ${name} has duplicate pin ${pin}`);
      }
      seenPins.add(pin);
    }

    if (rawLabels !== undefined) {
      if (!Array.isArray(rawLabels)) {
        errors.push(`${path}: connector ${name} pinlabels must be a list`);
      } else if (rawLabels.length !== pins.length) {
        errors.push(
          `${path}: connector ${name} pins.length (${pins.length}) !== pinlabels.length (${rawLabels.length})`,
        );
      }
    }

    const isJ8 =
      name === "J8" ||
      String(spec.type ?? "").toLowerCase() === "raspberry pi gpio";
    if (isJ8) {
      const labels = Array.isArray(rawLabels) ? rawLabels.map(String) : [];
      pins.forEach((pinStr, idx) => {
        if (!/^\d+$/.test(pinStr)) {
          errors.push(
            `${path}: ${name} pin "${pinStr}" is not a valid J8 physical pin number`,
          );
          return;
        }
        const physical = Number(pinStr);
        const pinSpec = RPI_J8_PINS.get(physical);
        if (!pinSpec) {
          errors.push(
            `${path}: ${name} pin ${physical} is outside Raspberry Pi 40-pin J8 range (1..40)`,
          );
          return;
        }
        const label = labels[idx] ?? pinStr;
        j8Pins.push({ sheet: path, physical, label, spec: pinSpec });

        if (
          pinSpec.kind === "3V3" ||
          pinSpec.kind === "5V" ||
          pinSpec.kind === "GND"
        ) {
          if (!isRailLabel(label, pinSpec.kind)) {
            errors.push(
              `${path}: ${name} pin ${physical} is dedicated ${pinSpec.kind}, cannot carry signal "${label}"`,
            );
          }
        } else if (pinSpec.kind === "ID_EEPROM") {
          errors.push(
            `${path}: ${name} pin ${physical} (BCM GPIO${pinSpec.bcm}) is reserved HAT ID EEPROM and must not be wired ("${label}")`,
          );
        } else if (looksLikeAnyRail(label)) {
          errors.push(
            `${path}: ${name} pin ${physical} (BCM GPIO${pinSpec.bcm}) is a GPIO pin, cannot carry power/ground rail "${label}"`,
          );
        }
      });
    }
  }

  for (const [name, rawCable] of Object.entries(cables)) {
    if (!rawCable || typeof rawCable !== "object" || Array.isArray(rawCable)) {
      errors.push(`${path}: cable ${name} must be a mapping`);
      continue;
    }
    const colors = Array.isArray(rawCable.colors) ? rawCable.colors : undefined;
    const wirelabels = Array.isArray(rawCable.wirelabels)
      ? rawCable.wirelabels
      : undefined;
    if (colors && wirelabels && colors.length !== wirelabels.length) {
      errors.push(
        `${path}: cable ${name} colors.length (${colors.length}) !== wirelabels.length (${wirelabels.length})`,
      );
    }
    if (rawCable.wirecount !== undefined) {
      const count = Number(rawCable.wirecount);
      if (colors && colors.length !== count) {
        errors.push(
          `${path}: cable ${name} wirecount (${count}) !== colors.length (${colors.length})`,
        );
      }
      if (wirelabels && wirelabels.length !== count) {
        errors.push(
          `${path}: cable ${name} wirecount (${count}) !== wirelabels.length (${wirelabels.length})`,
        );
      }
    }
  }

  for (const chain of doc.connections ?? []) {
    if (!Array.isArray(chain)) {
      errors.push(`${path}: connection chain must be a list`);
      continue;
    }
    for (const item of chain) {
      let designator: string;
      try {
        [designator] = entry(item, path);
      } catch {
        continue;
      }
      if (!(designator in connectors) && !(designator in cables)) {
        errors.push(
          `${path}: connection references unknown connector or cable "${designator}"`,
        );
      }
    }
  }

  return { errors, j8Pins };
}

export function verifyMultiSheetJ8(usages: J8Usage[]): string[] {
  const errors: string[] = [];
  const byPin = new Map<number, J8Usage[]>();
  for (const u of usages) {
    const list = byPin.get(u.physical) ?? [];
    list.push(u);
    byPin.set(u.physical, list);
  }
  for (const [pin, list] of byPin.entries()) {
    if (list.length <= 1) continue;
    const kind = list[0].spec.kind;
    if (kind === "3V3" || kind === "5V" || kind === "GND") continue;
    const desc = list.map((u) => `${u.sheet} (${u.label})`).join(", ");
    errors.push(
      `J8 pin ${pin} (BCM GPIO${list[0].spec.bcm}) reused across multiple sheets: ${desc}`,
    );
  }
  return errors;
}

export function parseConfigDirectives(configText: string): string[] {
  return configText
    .split(/\r?\n/)
    .map((line) => line.replace(/#.*$/, "").trim())
    .filter(Boolean);
}

export function verifyRingGpioConfig(
  wiringIoYaml: string,
  ringConfigTxt: string,
  wiringPath = "hardware/ring/wiring-io.yml",
  configPath = "buildroot/board/raspberrypizero2w/config.txt",
): string[] {
  const errors: string[] = [];
  const { j8Pins } = verifyWiringYaml(wiringIoYaml, wiringPath);

  const buttonBcms = new Set<number>();
  const relayBcms = new Set<number>();
  let hasI2c = false;

  for (const usage of j8Pins) {
    if (usage.spec.bcm === undefined) continue;
    if (/^BUTTON\d+$/i.test(usage.label)) {
      buttonBcms.add(usage.spec.bcm);
    } else if (/^RELAY\d+$/i.test(usage.label)) {
      relayBcms.add(usage.spec.bcm);
    } else if (/^I2C_(SDA|SCL)$/i.test(usage.label)) {
      hasI2c = true;
    }
  }

  const directives = parseConfigDirectives(ringConfigTxt);
  const configInputsPu = new Set<number>();
  const configOutputsDh = new Set<number>();

  for (const line of directives) {
    const match = /^gpio=([0-9,]+)=(.+)$/.exec(line);
    if (!match) continue;
    const pins = match[1].split(",").map(Number);
    const flags = new Set(match[2].split(",").map((f) => f.trim()));
    if (flags.has("ip") && flags.has("pu")) {
      for (const p of pins) configInputsPu.add(p);
    }
    if (flags.has("op") && flags.has("dh")) {
      for (const p of pins) configOutputsDh.add(p);
    }
  }

  const sameSet = (a: Set<number>, b: Set<number>) =>
    a.size === b.size && [...a].every((v) => b.has(v));

  const fmt = (s: Set<number>) =>
    [...s].sort((a, b) => a - b).join(",") || "(none)";

  if (buttonBcms.size === 0) {
    errors.push(`${wiringPath}: no BUTTON* pins found on J8`);
  } else if (!sameSet(buttonBcms, configInputsPu)) {
    errors.push(
      `Ring button GPIO mismatch: ${wiringPath} uses BCM [${fmt(buttonBcms)}], ${configPath} sets ip,pu on [${fmt(configInputsPu)}]`,
    );
  }

  if (relayBcms.size === 0) {
    errors.push(`${wiringPath}: no RELAY* pins found on J8`);
  } else if (!sameSet(relayBcms, configOutputsDh)) {
    errors.push(
      `Ring relay GPIO mismatch: ${wiringPath} uses BCM [${fmt(relayBcms)}], ${configPath} sets op,dh on [${fmt(configOutputsDh)}]`,
    );
  }

  if (hasI2c && !directives.includes("dtparam=i2c_arm=on")) {
    errors.push(
      `${wiringPath} wires I2C pins on J8, but ${configPath} does not set dtparam=i2c_arm=on`,
    );
  }

  return errors;
}

export function verifyBoardUart(
  boardName: string,
  configText: string,
  inittabText: string,
  expectedUart?: "ttyAMA0" | "ttyS0",
): string[] {
  const errors: string[] = [];
  const directives = parseConfigDirectives(configText);

  if (!directives.includes("enable_uart=1")) {
    errors.push(`${boardName}: config.txt must set enable_uart=1`);
  }

  const btDisabled = directives.includes("dtoverlay=disable-bt");
  const krnbtEnabled = directives.includes("dtparam=krnbt=on");

  if (btDisabled && krnbtEnabled) {
    errors.push(
      `${boardName}: config.txt sets both dtoverlay=disable-bt and dtparam=krnbt=on`,
    );
    return errors;
  }

  let requiredTty: "ttyAMA0" | "ttyS0";
  let forbiddenTty: "ttyAMA0" | "ttyS0";
  if (btDisabled) {
    requiredTty = "ttyAMA0";
    forbiddenTty = "ttyS0";
  } else if (krnbtEnabled) {
    requiredTty = "ttyS0";
    forbiddenTty = "ttyAMA0";
  } else {
    errors.push(
      `${boardName}: config.txt must explicitly set dtoverlay=disable-bt or dtparam=krnbt=on`,
    );
    return errors;
  }

  if (expectedUart && requiredTty !== expectedUart) {
    errors.push(
      `${boardName}: expected UART ${expectedUart}, but config.txt routes serial0 to ${requiredTty}`,
    );
  }

  const gettyDevices = inittabText
    .split(/\r?\n/)
    .map((line) => line.replace(/#.*$/, "").trim())
    .filter((line) => /\bgetty\b/.test(line))
    .flatMap((line) => line.match(/\b(ttyAMA0|ttyS0)\b/g) ?? []);

  if (!gettyDevices.includes(requiredTty)) {
    errors.push(
      `${boardName}: inittab must run getty on ${requiredTty} (found: ${gettyDevices.join(", ") || "none"})`,
    );
  }
  if (gettyDevices.includes(forbiddenTty)) {
    errors.push(
      `${boardName}: inittab must not run getty on ${forbiddenTty} when config.txt routes serial0 to ${requiredTty}`,
    );
  }

  return errors;
}

export function extractYamlCableSchedule(
  source: string,
  path: string,
): CableScheduleRow[] {
  const doc = parseWiringDoc(source, path);
  const cables = doc.cables ?? {};
  const rows: CableScheduleRow[] = [];

  for (const [id, rawCable] of Object.entries(cables)) {
    if (!rawCable || typeof rawCable !== "object" || Array.isArray(rawCable)) {
      continue;
    }
    const colors = Array.isArray(rawCable.colors) ? rawCable.colors : [];
    const wirelabels = Array.isArray(rawCable.wirelabels)
      ? rawCable.wirelabels
      : [];
    const conductors = Number(
      rawCable.wirecount ?? Math.max(colors.length, wirelabels.length),
    );
    const gauge = String(rawCable.gauge ?? "")
      .trim()
      .replace(/\s+/g, " ");
    const lengthMeters = Number(rawCable.length ?? 0);
    const lengthMm = Math.round(lengthMeters * 1000);
    const totalMeters = Math.round(conductors * lengthMeters * 100) / 100;
    rows.push({ id, conductors, gauge, lengthMm, totalMeters });
  }
  return rows;
}

export function parseBomCableSchedule(bomMarkdown: string): {
  cables: CableScheduleRow[];
  procurementCutMeters: Map<string, number>;
  errors: string[];
} {
  const cables: CableScheduleRow[] = [];
  const procurementCutMeters = new Map<string, number>();
  const errors: string[] = [];

  for (const rawLine of bomMarkdown.split(/\r?\n/)) {
    const line = rawLine.trim();
    if (!line.startsWith("|")) continue;
    const cells = line
      .split("|")
      .slice(1, -1)
      .map((c) => c.trim());

    if (cells.length === 5 && /^W\d+$/.test(cells[0])) {
      const id = cells[0];
      const condMatch = /^(\d+)\s*[×x]\s*(\d+\s*AWG)$/i.exec(cells[2]);
      const lenMatch = /^(\d+)\s*mm$/i.exec(cells[3]);
      const totMatch = /^([\d.]+)\s*m$/i.exec(cells[4]);
      if (!condMatch || !lenMatch || !totMatch) {
        errors.push(`BOM row for ${id} has unparseable fields: ${line}`);
        continue;
      }
      cables.push({
        id,
        conductors: Number(condMatch[1]),
        gauge: condMatch[2].replace(/\s+/g, " ").toUpperCase(),
        lengthMm: Number(lenMatch[1]),
        totalMeters: Math.round(Number(totMatch[1]) * 100) / 100,
      });
    } else if (cells.length === 2) {
      const gaugeMatch = /^(\d+\s*AWG)\s+internal wire$/i.exec(cells[0]);
      const cutMatch = /^([\d.]+)\s*m\s+cut\b/i.exec(cells[1]);
      if (gaugeMatch && cutMatch) {
        procurementCutMeters.set(
          gaugeMatch[1].replace(/\s+/g, " ").toUpperCase(),
          Math.round(Number(cutMatch[1]) * 100) / 100,
        );
      }
    }
  }

  return { cables, procurementCutMeters, errors };
}

export function verifyChimeBomConsistency(
  wiringYaml: string,
  bomMarkdown: string,
  wiringPath = "hardware/chime/wiring.yml",
  bomPath = "hardware/chime/bom.md",
): string[] {
  const errors: string[] = [];
  const yamlRows = extractYamlCableSchedule(wiringYaml, wiringPath);
  const bom = parseBomCableSchedule(bomMarkdown);
  errors.push(...bom.errors);

  const yamlById = new Map(yamlRows.map((r) => [r.id, r]));
  const bomById = new Map(bom.cables.map((r) => [r.id, r]));

  for (const [id, y] of yamlById) {
    const b = bomById.get(id);
    if (!b) {
      errors.push(`${bomPath}: missing cable ${id} declared in ${wiringPath}`);
      continue;
    }
    if (y.conductors !== b.conductors) {
      errors.push(
        `${bomPath}: cable ${id} conductor count ${b.conductors} !== ${wiringPath} (${y.conductors})`,
      );
    }
    if (y.gauge.toUpperCase() !== b.gauge.toUpperCase()) {
      errors.push(
        `${bomPath}: cable ${id} gauge "${b.gauge}" !== ${wiringPath} ("${y.gauge}")`,
      );
    }
    if (y.lengthMm !== b.lengthMm) {
      errors.push(
        `${bomPath}: cable ${id} length ${b.lengthMm} mm !== ${wiringPath} (${y.lengthMm} mm)`,
      );
    }
    if (Math.abs(y.totalMeters - b.totalMeters) > 0.001) {
      errors.push(
        `${bomPath}: cable ${id} total length ${b.totalMeters} m !== ${wiringPath} (${y.totalMeters} m)`,
      );
    }
  }

  for (const id of bomById.keys()) {
    if (!yamlById.has(id)) {
      errors.push(`${bomPath}: lists cable ${id} not present in ${wiringPath}`);
    }
  }

  const expectedByGauge = new Map<string, number>();
  for (const row of yamlRows) {
    const key = row.gauge.toUpperCase();
    expectedByGauge.set(
      key,
      Math.round(((expectedByGauge.get(key) ?? 0) + row.totalMeters) * 100) /
        100,
    );
  }
  for (const [gauge, expectedCut] of expectedByGauge) {
    const actualCut = bom.procurementCutMeters.get(gauge);
    if (actualCut === undefined) {
      errors.push(
        `${bomPath}: missing procurement allowance row for ${gauge} internal wire`,
      );
    } else if (Math.abs(actualCut - expectedCut) > 0.001) {
      errors.push(
        `${bomPath}: ${gauge} procurement cut total ${actualCut.toFixed(2)} m !== ${wiringPath} sum (${expectedCut.toFixed(2)} m)`,
      );
    }
  }

  return errors;
}

export function verifyRepository(repoRoot: string): string[] {
  const read = (rel: string) => readFileSync(resolve(repoRoot, rel), "utf8");
  const errors: string[] = [];

  const chimeWiringPath = "hardware/chime/wiring.yml";
  const ringIoPath = "hardware/ring/wiring-io.yml";
  const ringWiringPaths = readdirSync(resolve(repoRoot, "hardware/ring"))
    .filter((name) => /^wiring-.*\.ya?ml$/.test(name))
    .sort()
    .map((name) => `hardware/ring/${name}`);
  if (!ringWiringPaths.includes(ringIoPath)) {
    errors.push(`${ringIoPath}: missing (required GPIO source for Ring)`);
  }

  const chimeWiring = read(chimeWiringPath);
  const chimeResult = verifyWiringYaml(chimeWiring, chimeWiringPath);
  errors.push(...chimeResult.errors);

  const ringJ8Usages: J8Usage[] = [];
  let ringWiringIo = "";
  for (const rel of ringWiringPaths) {
    const content = read(rel);
    if (rel === ringIoPath) ringWiringIo = content;
    const res = verifyWiringYaml(content, rel);
    errors.push(...res.errors);
    ringJ8Usages.push(...res.j8Pins);
  }
  errors.push(...verifyMultiSheetJ8(ringJ8Usages));

  const ringConfig = read("buildroot/board/raspberrypizero2w/config.txt");
  const ringInittab = read(
    "buildroot/board/raspberrypizero2w/rootfs_overlay/etc/inittab",
  );
  const chimeConfig = read("buildroot/board/raspberrypi0w/config.txt");
  const chimeInittab = read(
    "buildroot/board/raspberrypi0w/rootfs_overlay/etc/inittab",
  );

  errors.push(...verifyRingGpioConfig(ringWiringIo, ringConfig));
  errors.push(
    ...verifyBoardUart(
      "chime (raspberrypi0w)",
      chimeConfig,
      chimeInittab,
      "ttyAMA0",
    ),
  );
  errors.push(
    ...verifyBoardUart(
      "ring (raspberrypizero2w)",
      ringConfig,
      ringInittab,
      "ttyS0",
    ),
  );

  const chimeBom = read("hardware/chime/bom.md");
  errors.push(...verifyChimeBomConsistency(chimeWiring, chimeBom));

  return errors;
}

if (import.meta.main) {
  const repoRoot = resolve(import.meta.dir, "../..");
  const errors = verifyRepository(repoRoot);
  if (errors.length > 0) {
    for (const err of errors) {
      console.error(`[wiring-verify] ERROR: ${err}`);
    }
    console.error(`[wiring-verify] ${errors.length} check(s) failed`);
    process.exit(1);
  }
  console.log("[wiring-verify] all hardware and wiring checks passed");
}
