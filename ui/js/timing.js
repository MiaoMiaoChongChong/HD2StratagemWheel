// PresentMon console captures contain one record per line. A quoted application
// path may contain commas, and quotes within a field are escaped by doubling.
function timingCsvRow(line) {
  if (!line.includes('"')) return line.split(",");
  const fields = [];
  let value = "";
  let quoted = false;
  for (let i = 0; i < line.length; i++) {
    const ch = line[i];
    if (ch === '"') {
      if (quoted && line[i + 1] === '"') {
        value += '"';
        i++;
      } else {
        quoted = !quoted;
      }
    } else if (ch === "," && !quoted) {
      fields.push(value);
      value = "";
    } else {
      value += ch;
    }
  }
  fields.push(value);
  return quoted ? [] : fields;
}

async function analyzeTimingCsv(csv, requestId = timingRequestId) {
  const lines = csv.matchAll(/[^\r\n]+/g);
  const header = timingCsvRow((lines.next().value?.[0] || "").trim()).map(s => s.trim().toLowerCase());
  const app = header.indexOf("application");
  const pid = header.indexOf("processid");
  const chain = header.indexOf("swapchainaddress");
  const simulation = header.indexOf("msbetweensimulationstart");
  const frameType = header.indexOf("frametype");
  const timestampNames = ["cpustarttimeinms", "cpustarttimeinseconds", "cpustartqpctimeinms",
    "cpustarttime", "cpustartqpctime", "timeinms", "timeinseconds"];
  const time = timestampNames.map(name => header.indexOf(name)).find(index => index >= 0) ?? -1;
  if (app < 0 || (simulation < 0 && (time < 0 || frameType < 0))) return null;
  const scale = header[time]?.endsWith("inseconds") ? 1000 : 1;
  const generated = new Set(["intel xess-fg", "amd afmf", "amd fsr-fg"]);
  const streams = new Map();
  let main = null;
  let n = 0;
  for (const [line] of lines) {
    if (++n % 4096 === 0) {
      await new Promise(resolve => setTimeout(resolve, 0));
      if (requestId !== timingRequestId) return null;
    }
    const row = timingCsvRow(line);
    if (row.length !== header.length || !/(^|[\\/])helldivers2\.exe$/i.test(row[app].trim())) continue;
    // Never subtract timestamps belonging to different processes or swap chains.
    const key = [row[pid], row[chain]].join("/");
    let stream = streams.get(key);
    if (!stream) {
      stream = { sim: [], intervals: [], previous: NaN, tagged: false, unknown: false, rows: 0 };
      streams.set(key, stream);
    }
    stream.rows++;
    if (!main || stream.rows > main.rows) main = stream;
    const type = row[frameType]?.trim().toLowerCase();
    if (generated.has(type)) {
      stream.tagged = true;
      continue;
    }
    const ms = Number(row[simulation]);
    if (ms >= 1 && ms <= 1000) stream.sim.push(ms);
    if (time < 0 || frameType < 0) continue;
    if (type !== "application") {
      stream.unknown = true;
      continue;
    }
    const start = Number(row[time].trim() || NaN) * scale;
    if (!Number.isFinite(start) || start < 0) {
      stream.previous = NaN;
      continue;
    }
    const delta = start - stream.previous;
    if (delta >= 1 && delta <= 1000) stream.intervals.push(delta);
    stream.previous = start;
  }
  if (!main) return null;
  // PresentMon can label unclassified frames as Application. Require positive
  // evidence of generation before relying on application timestamps alone.
  const sim = main.sim.length >= 300;
  if (!sim && (!main.tagged || main.unknown || main.intervals.length < 300)) return null;
  const samples = sim ? main.sim : main.intervals;
  samples.sort((a, b) => a - b);
  const ms = samples[Math.ceil(samples.length * 0.99) - 1];
  return { ms, count: samples.length, sim };
}

let timingRequestId = 0;
let timingSample = null;
let timingMessage = "";

function resetTimingSuggestion(message = "") {
  timingRequestId++;
  timingSample = null;
  timingMessage = message;
  document.getElementById("inpBaseFps").value = "";
  renderTimingSuggestion();
}

function previewBaseFps() {
  timingRequestId++;
  const input = document.getElementById("inpBaseFps");
  const fps = input.valueAsNumber;
  timingSample = fps >= 10 && fps <= 1000 ? { ms: 1000 / fps, count: 0 } : null;
  timingMessage = !timingSample && (input.value || input.validity.badInput) ? "timingFpsRange" : "";
  renderTimingSuggestion();
}

async function readTimingCapture(input) {
  const file = input.files[0];
  if (!file) return;
  input.value = "";
  if (file.size > 32 * 1024 * 1024) return resetTimingSuggestion("timingCsvLarge");
  resetTimingSuggestion("timingReading");
  const requestId = timingRequestId;
  let sample = null;
  try {
    const csv = await file.text();
    if (requestId !== timingRequestId) return;
    sample = await analyzeTimingCsv(csv, requestId);
  } catch {
    // A failed file read leaves manual calibration available.
  }
  if (requestId !== timingRequestId) return;
  timingSample = sample;
  timingMessage = sample ? "" : "timingCsvError";
  renderTimingSuggestion();
}

function timingFloor(ms) {
  // Ignore sub-microsecond noise from subtracting floating-point timestamps.
  return Math.min(150, Math.max(30, Math.ceil(ms * 1.2 - 1e-6)));
}

function renderTimingSuggestion() {
  const d = dict();
  const text = document.getElementById("timingSuggestion");
  const button = document.getElementById("applyTimingFloor");
  if (!timingSample) {
    text.textContent = d[timingMessage] || "";
    button.hidden = true;
    return;
  }
  const { ms, count, sim } = timingSample;
  const floor = timingFloor(ms);
  text.textContent = d.timingSuggestion(ms, floor, count, sim);
  button.hidden = numVal("inpHoldMs", 0) >= floor && numVal("inpGapMs", 0) >= floor;
}

function applyTimingFloor() {
  if (!timingSample) return;
  const floor = timingFloor(timingSample.ms);
  for (const id of ["inpHoldMs", "inpGapMs"]) {
    if (numVal(id, 0) < floor) document.getElementById(id).value = floor;
  }
  markDirty();
  renderTimingSuggestion();
}
