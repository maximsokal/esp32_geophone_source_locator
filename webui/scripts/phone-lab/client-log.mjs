/*
 * Reading the lines of POST /api/client-log (client-log.txt of a Phone Lab run, or "PHONE ..." lines of the board's serial log).
 * One line is one record, except that a long record is sent in parts: "NAME ~7.2/4~ <chunk>" (record 7, part 2 of 4).
 */
const LINE = /^(?:.*?\s)?(INFO|WARN|ERROR)\|(\d+)\|(.*)$/;
const PART = /^(\S+) ~(\d+)\.(\d+)\/(\d+)~ (.*)$/s;

function record(level, timeMs, text, complete) {
  const split = text.indexOf(' | ');
  const name = split < 0 ? text : text.slice(0, split);
  const payload = split < 0 ? null : text.slice(split + 3);
  let data = payload;
  if (payload !== null) { try { data = JSON.parse(payload); } catch { /* plain text, or a record that lost parts */ } }
  return { level, timeMs, name, data, complete };
}

/** @returns {Array<{level:string,timeMs:number,name:string,data:unknown,complete:boolean}>} records in the order their first line arrived */
export function joinClientLogParts(lines) {
  const out = [];
  const open = new Map();
  for (const line of lines) {
    const match = LINE.exec(line.replace(/\r$/, ''));
    if (match === null) continue;
    const [, level, time, message] = match;
    const part = PART.exec(message);
    if (part === null) { out.push(record(level, Number(time), message, true)); continue; }
    const [, name, id, index, total, chunk] = part;
    const key = `${name}#${id}#${time}`;
    let pending = open.get(key);
    if (pending === undefined) {
      pending = { at: out.length, level, timeMs: Number(time), chunks: new Array(Number(total)).fill(null) };
      open.set(key, pending);
      out.push(null);
    }
    pending.chunks[Number(index) - 1] = chunk;
    const complete = pending.chunks.every((value) => value !== null);
    out[pending.at] = record(pending.level, pending.timeMs, pending.chunks.map((value) => value ?? '').join(''), complete);
    if (complete) open.delete(key);
  }
  return out;
}

/* node scripts/phone-lab/client-log.mjs <client-log.txt or a serial log> [NAME_PREFIX]: one JSON record per line, parts joined. */
if (process.argv[1] !== undefined && import.meta.url.endsWith(process.argv[1].split(/[\\/]/).pop())) {
  const [file, prefix = ''] = process.argv.slice(2);
  if (file === undefined) process.stderr.write('usage: node scripts/phone-lab/client-log.mjs <file> [NAME_PREFIX]\n');
  else {
    const { readFileSync } = await import('node:fs');
    for (const item of joinClientLogParts(readFileSync(file, 'utf8').split('\n'))) {
      if (item.name.startsWith(prefix)) process.stdout.write(`${JSON.stringify(item)}\n`);
    }
  }
}
