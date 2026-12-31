// Opens the app in Chrome and waits until the synth is on the screen: node starts.mjs chrome drip.html
import { spawn } from 'node:child_process';
import { mkdtempSync, readFileSync, existsSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';

const [chrome, file] = process.argv.slice(2);
const home = mkdtempSync(join(tmpdir(), 'drip-')), began = Date.now();
const browser = spawn(chrome, ['--headless', '--no-sandbox', '--remote-debugging-port=0', `--user-data-dir=${home}`,
  '--window-size=1280,860', 'about:blank'], { stdio: 'ignore' });
const done = (code, text) => { console.log(text); browser.kill(); process.exit(code); };
browser.on('error', e => done(1, `Chrome did not start: ${e.message}`));
const sleep = ms => new Promise(go => setTimeout(go, ms));
setTimeout(() => done(1, `The synth was not on the screen after a minute. Last seen: ${seen}`), 60000);

let seen = 'no page';
const portFile = join(home, 'DevToolsActivePort');
while (!existsSync(portFile) || !readFileSync(portFile, 'utf8').includes('\n')) await sleep(100);
const port = readFileSync(portFile, 'utf8').split('\n')[0];
let page;
while (!(page = (await (await fetch(`http://127.0.0.1:${port}/json`)).json()).find(p => p.type === 'page'))) await sleep(100);

const socket = new WebSocket(page.webSocketDebuggerUrl), waiting = new Map();
await new Promise(go => { socket.onopen = go; });
let count = 0;
const ask = (method, params = {}) => new Promise(go => {
  waiting.set(++count, go);
  socket.send(JSON.stringify({ id: count, method, params }));
});
socket.onmessage = ({ data }) => {
  const m = JSON.parse(data);
  if (m.id) { waiting.get(m.id)(m.result); waiting.delete(m.id); }
  if (m.method === 'Runtime.exceptionThrown') {
    const e = m.params.exceptionDetails;
    done(1, `The page failed: ${e.exception?.description ?? e.text}`);
  }
};
await ask('Runtime.enable');
await ask('Page.enable');
await ask('Page.navigate', { url: pathToFileURL(resolve(file)).href });

// The canvas is one flat color until the sound code has run and drawn the panel.
const look = `(() => {
  const c = document.querySelector('canvas');
  if (!c) return 'no canvas';
  const d = new Uint32Array(c.getContext('2d').getImageData(0, 0, c.width, c.height).data.buffer);
  const text = document.body.innerText.trim();
  return new Set(d).size > 100 ? 'drawn' : 'nothing drawn, canvas ' + c.width + 'x' + c.height + ', the page says: ' + text;
})()`;
for (;;) {
  seen = (await ask('Runtime.evaluate', { expression: look })).result.value;
  if (seen === 'drawn') break;
  if (seen?.includes('needs a browser')) done(1, seen);
  await sleep(200);
}

// A tiled laptop window can be just as tall and narrow as a phone.
const checkFit = async (width, height, { mobile = false, turned = false } = {}) => {
  await ask('Emulation.setTouchEmulationEnabled', { enabled: mobile });
  await ask('Emulation.setDeviceMetricsOverride', { width, height, screenWidth: width, screenHeight: height, deviceScaleFactor: 1, mobile });
  const { result } = await ask('Runtime.evaluate', {
    expression: `new Promise(resolve => requestAnimationFrame(() => {
      const { width, height } = document.querySelector('canvas').getBoundingClientRect();
      resolve([width, height]);
    }))`, awaitPromise: true, returnByValue: true,
  });
  const [w, h] = result.value;
  const ratio = turned ? 760 / 1200 : 1200 / 760;
  if (Math.abs(w - Math.min(width, height * ratio)) > 1 || Math.abs(h - w / ratio) > 1)
    done(1, `Unexpected panel size ${w}x${h} in a ${width}x${height} ${mobile ? 'phone' : 'desktop'} window.`);
};
await checkFit(600, 900);
await checkFit(2560, 1440);
await checkFit(390, 844);
await checkFit(390, 844, { mobile: true, turned: true });
await checkFit(844, 390, { mobile: true });
done(0, `The synth was drawn and fit desktop and phone screens in ${((Date.now() - began) / 1000).toFixed(1)} s.`);
