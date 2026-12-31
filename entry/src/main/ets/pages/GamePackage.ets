import { fileIo, hash, picker } from '@kit.CoreFileKit';
import { common } from '@kit.AbilityKit';

// Pinned to the exact client used to build the guest manifest and native bridges.
export const APK_NAME: string = 'StarRailCloud_4.8.0.apk';
export const APK_VERSION: string = '4.8.0';
const EXPECTED_SIZE: number = 83281483;
const EXPECTED_SHA256: string = '3543a905d7621022d2fc1e7b918e779eba109fad1d02623f1211551b6ed53a1e';

export enum PackageResult {
  Missing,
  Valid,
  Mismatch,
  Cancelled,
  Unreadable
}

export class GamePackage {
  private folder: string;
  private target: string;
  private marker: string;

  constructor(context: common.UIAbilityContext) {
    this.folder = context.filesDir + '/a2oh-cloud-probe';
    this.target = this.folder + '/' + APK_NAME;
    // Older builds unpacked a bundled APK at the same path. Require a picker import on upgrade.
    this.marker = this.folder + '/player-imported';
  }

  private async matches(path: string): Promise<boolean> {
    const info = await fileIo.stat(path);
    return info.isFile() && info.size === EXPECTED_SIZE &&
      (await hash.hash(path, 'sha256')).toLowerCase() === EXPECTED_SHA256;
  }

  async check(): Promise<PackageResult> {
    try {
      if (!fileIo.accessSync(this.marker) || !fileIo.accessSync(this.target)) return PackageResult.Missing;
      return await this.matches(this.target) ? PackageResult.Valid : PackageResult.Mismatch;
    } catch (_) {
      return PackageResult.Unreadable;
    }
  }

  async select(context: common.UIAbilityContext, onStart: () => void): Promise<PackageResult> {
    const options = new picker.DocumentSelectOptions();
    options.maxSelectNumber = 1;
    options.fileSuffixFilters = ['APK|.apk'];
    const chooser = new picker.DocumentViewPicker(context);
    const selected = await chooser.select(options);
    if (selected.length !== 1) return PackageResult.Cancelled;
    onStart();
    if (!fileIo.accessSync(this.folder)) fileIo.mkdirSync(this.folder, true);
    const pending = this.target + '.import';
    // Never execute or unpack the external URI. Verify the private snapshot before replacement.
    try {
      const input = await fileIo.open(selected[0], fileIo.OpenMode.READ_ONLY);
      try {
        const info = await fileIo.stat(input.fd);
        if (!info.isFile() || info.size !== EXPECTED_SIZE) return PackageResult.Mismatch;
        const output = await fileIo.open(pending,
          fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY);
        try {
          await fileIo.copyFile(input.fd, output.fd);
        } finally {
          await fileIo.close(output);
        }
      } finally {
        await fileIo.close(input);
      }
      if (!await this.matches(pending)) return PackageResult.Mismatch;
      await fileIo.rename(pending, this.target);
      const marker = await fileIo.open(this.marker, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY);
      await fileIo.close(marker);
      return PackageResult.Valid;
    } finally {
      if (fileIo.accessSync(pending)) fileIo.unlinkSync(pending);
    }
  }
}