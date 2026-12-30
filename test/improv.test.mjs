// Wi-Fi setup as the flasher page does it, with the library that ESP Web Tools uses.
//   npm install --no-save improv-wifi-serial-sdk@2.10.0 && node improv.test.mjs <improv_stdio>
import assert from "node:assert";
import { spawn } from "node:child_process";
import { registerHooks } from "node:module";
import { Readable, Writable } from "node:stream";

registerHooks({     // the library is written for bundlers and leaves ".js" out of some imports
  resolve: (s, c, next) => { try { return next(s, c); } catch (e) { return next(s + ".js", c); } },
});
const { ImprovSerial } = await import("improv-wifi-serial-sdk/dist/serial.js");

const speaker = spawn(process.argv[2], { stdio: ["pipe", "pipe", "inherit"] });
const port = { readable: Readable.toWeb(speaker.stdout), writable: Writable.toWeb(speaker.stdin) };
const quiet = { log() {}, debug() {}, error: (...a) => console.error(...a) };
const improv = new ImprovSerial(port, quiet);

const info = await improv.initialize(3000);
assert.deepEqual([info.firmware, info.version, info.chipFamily, info.name], ["tempus-speaker", "1.0.0", "ESP32-S3", "ESP Speaker"]);
assert.equal(improv.state, 2);
assert.deepEqual((await improv.scan(3000)).map((n) => [n.name, n.rssi, n.secured]), [["Hjemme æøå", -50, true], ["Open", -80, false]]);
await assert.rejects(improv.provision("Hjemme æøå", "wrong", 3000), "a wrong password must be reported");
await improv.provision("Hjemme æøå", "kode 123", 3000);
assert.equal(improv.nextUrl, "http://192.168.1.50/");
assert.equal(improv.state, 4);
await assert.rejects(improv.requestNetworkState(1000), "newer commands are answered with 'unknown'");
await improv.requestCurrentState(1000);
console.log("Improv Wi-Fi setup: ok");
process.exit(0);
