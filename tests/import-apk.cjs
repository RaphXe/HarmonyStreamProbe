const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const crypto = require('node:crypto');
const assert = require('node:assert/strict');
const ts = require('typescript');
const { test } = require('node:test');

// Run the actual ArkTS import logic against a private temporary folder.
// Only the picker and filesystem adapter are substituted.
const source = fs.readFileSync('entry/src/main/ets/pages/GamePackage.ets', 'utf8');
const compiled = ts.transpileModule(source, {
  compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2020 }
});
const api = {};
let selection = [];
let failCopy = false;
const kit = {
  fileIo: {
    OpenMode: { CREATE: fs.constants.O_CREAT, WRITE_ONLY: fs.constants.O_WRONLY, TRUNC: fs.constants.O_TRUNC, READ_ONLY: fs.constants.O_RDONLY },
    accessSync: fs.existsSync,
    mkdirSync: dir => fs.mkdirSync(dir, { recursive: true }),
    open: fs.promises.open,
    close: file => file.close(),
    stat: file => typeof file === 'number' ? fs.fstatSync(file) : fs.promises.stat(file),
    copyFile: (input, output) => {
      if (failCopy) throw new Error('I/O interrupted');
      fs.writeFileSync(output, fs.readFileSync(input));
    },
    rename: fs.promises.rename,
    unlinkSync: fs.unlinkSync
  },
  hash: { hash: (file, algorithm) => crypto.createHash(algorithm).update(fs.readFileSync(file)).digest('hex').toUpperCase() },
  picker: {
    DocumentSelectOptions: class {},
    DocumentViewPicker: class { select() { return selection; } }
  }
};
const load = new Function('require', 'exports', compiled.outputText);
load(name => name === '@kit.CoreFileKit' ? kit : {}, api);

test('require a player import and preserve a verified APK on every failed replacement', async t => {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'launcher-'));
  t.after(() => fs.rmSync(root, { recursive: true, force: true }));
  const original = process.argv[2];
  assert.ok(original, 'Pass the local original APK as the only argument');
  const pkg = new api.GamePackage({ filesDir: root });
  const result = api.PackageResult;
  const choose = () => pkg.select({}, () => {});
  assert.equal(await pkg.check(), result.Missing);
  fs.mkdirSync(path.dirname(pkg.target), { recursive: true });
  fs.copyFileSync(original, pkg.target);
  assert.equal(await pkg.check(), result.Missing, 'legacy copy cannot unlock launcher');
  assert.equal(await choose(), result.Cancelled);
  const fake = path.join(root, 'other.apk');
  fs.writeFileSync(fake, 'invalid');
  selection = [fake];
  assert.equal(await choose(), result.Mismatch);
  selection = [original];
  assert.equal(await choose(), result.Valid);
  assert.equal(await pkg.check(), result.Valid);
  const bytes = fs.readFileSync(original);
  bytes[0] ^= 1;
  fs.writeFileSync(fake, bytes);
  selection = [fake];
  assert.equal(await choose(), result.Mismatch);
  assert.equal(await pkg.check(), result.Valid);
  selection = [original];
  failCopy = true;
  await assert.rejects(choose(), /interrupted/);
  assert.equal(fs.existsSync(pkg.target + '.import'), false);
  assert.equal(await pkg.check(), result.Valid);
  fs.writeFileSync(pkg.target, bytes);
  assert.equal(await pkg.check(), result.Mismatch);
  fs.unlinkSync(pkg.target);
  assert.equal(await pkg.check(), result.Missing);
});
