import { fileIo } from '@kit.CoreFileKit';
import { childProcessManager, common } from '@kit.AbilityKit';
import { image } from '@kit.ImageKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { inputMethod } from '@kit.IMEKit';
import { connection } from '@kit.NetworkKit';
import streamprobe from 'libstreamprobe.so';
import { GuestBrowser, BrowserPacket } from './GuestBrowser';
import { webview } from '@kit.ArkWeb';

import { GamePackage, PackageResult, APK_VERSION } from './GamePackage';
class GuestVideoRect {
  x: number;
  y: number;
  width: number;
  height: number;
  left: number;
  top: number;
  right: number;
  bottom: number;
  constructor(x: number = 0,
    y: number = 0,
    width: number = 0,
    height: number = 0,
    left: number = 0,
    top: number = 0,
    right: number = 0,
    bottom: number = 0) {
    this.x = x;
    this.y = y;
    this.width = width;
    this.height = height;
    this.left = left;
    this.top = top;
    this.right = right;
    this.bottom = bottom;
  }
}

interface GuestTouchPoint {
  id: number;
  x: number;
  y: number;
}
interface GuestTouchPacket {
  seq: number;
  action: string;
  points: GuestTouchPoint[];
}

interface GuestImeState {
  session: number;
  visible: boolean;
  start?: number;
  end?: number;
  inputType?: number;
  imeOptions?: number;
  secure?: boolean;
}

interface GuestImeCommand {
  action: string;
  session: number;
  text?: string;
  length?: number;
  start?: number;
  end?: number;
  direction?: number;
}

interface GuestNetworkState {
  available: boolean;
  validated: boolean;
  metered: boolean;
  bearer: string;
  downKbps?: number;
  upKbps?: number;
}

interface GuestCaRoot {
  name: string;
  pem: string;
}
interface GuestCaBundle {
  source: string;
  roots: GuestCaRoot[];
}

class VideoSurface extends XComponentController {
  created: (id: string) => void = (_id: string): void => {};
  destroyed: (id: string) => void = (_id: string): void => {};

  onSurfaceCreated(id: string): void {
    this.created(id);
  }

  onSurfaceDestroyed(id: string): void {
    this.destroyed(id);
  }
}

@Entry
@Component
struct Index {
  @State private ready: boolean = false;
  @State private processing: boolean = true;
  @State private notice: string = '';
  @State private compact: boolean = false;
  @State private guestFrame: image.PixelMap | undefined = undefined;
  @State private guestPid: number = 0;
  private guestRoot: string = '';
  @State private guestWidth: number = 0;
  @State private guestVideo: GuestVideoRect = new GuestVideoRect();
  private guestSurface: VideoSurface = new VideoSurface();
  private guestSurfaceId: string = '';
  private surfaceConnected: boolean = false;
  private shownVideo: boolean = false;
  @State private guestHeight: number = 0;
  @State private guestZoom: number = 1;
  @State private guestPanX: number = 0;
  @State private guestPanY: number = 0;
  private panTouchId: number = -1;
  private panStartX: number = 0;
  private panStartY: number = 0;
  @State private guestViewWidth: number = 0;
  @State private guestViewHeight: number = 0;
  private guestTouchSequence: number = 0;
  private guestTouchWriter: fileIo.File | undefined = undefined;
  private guestTouchIds: Set<number> = new Set<number>();
  @State private guestActive: boolean = false;
  @State private useDirectVideo: boolean = true;
  private guestFrameNumber: number = 0;
  private guestGeneration: number = 0;
  private guestAuditPid: number = 0;
  @State private guestStopRequested: boolean = false;
  private imeController: inputMethod.InputMethodController = inputMethod.getController();
  private imeState?: GuestImeState;
  private imeConnected: boolean = false;
  private imeAttached: boolean = false;
  private imeEventsRegistered: boolean = false;
  private imeChanging: boolean = false;
  private imePending: string[] = [];
  private networkRefreshing: boolean = false;
  private networkRefreshTime: number = 0;
  @State private browserOpen: boolean = false;
  @State private checkBrowser: boolean = false;
  @State private browserStatus: string = '';
  private checkController: webview.WebviewController = new webview.WebviewController();
  @State private webScripts: boolean = false;
  @State private webStorage: boolean = false;
  private browser: GuestBrowser = new GuestBrowser((event: BrowserPacket) => this.postBrowserEvent(event));
  aboutToAppear(): void {
    this.guestSurface.created = (id: string): void => {
      this.guestSurfaceId = id;
    };
    this.guestSurface.destroyed = (id: string): void => {
      if (this.guestSurfaceId === id) {
        this.guestSurfaceId = '';
        if (this.guestActive && this.surfaceConnected) hilog.warn(0, 'StreamProbe', 'GUEST_VIDEO_SURFACE_LOST');
      }
    };
    this.inspectPackage();
  }
  aboutToDisappear(): void {
    this.requestGuestStop();
    this.closeTouchWriter();
    this.guestGeneration += 1;
    this.releaseGuestIme();
  }

  private registerGuestImeEvents(): void {
    if (this.imeEventsRegistered) return;
    this.imeController.on('insertText', (value: string) => this.sendIme({action: 'insert', session: 0, text: value}));
    this.imeController.on('deleteLeft', (length: number) => this.sendIme({action: 'deleteLeft', session: 0, length: length}));
    this.imeController.on('deleteRight', (length: number) => this.sendIme({action: 'deleteRight', session: 0, length: length}));
    this.imeController.on('selectByRange', (range: inputMethod.Range) => this.sendIme({action: 'select', session: 0, start: range.start, end: range.end}));
    this.imeController.on('moveCursor', (direction: inputMethod.Direction) => this.sendIme({action: 'move', session: 0, direction: direction}));
    this.imeController.on('selectByMovement', (movement: inputMethod.Movement) => this.sendIme({action: 'move', session: 0, direction: movement.direction}));
    this.imeController.on('sendFunctionKey', (_key: inputMethod.FunctionKey) => this.sendIme({action: 'action', session: 0}));
    this.imeController.on('handleExtendAction', (action: inputMethod.ExtendAction) => {
      if (action === inputMethod.ExtendAction.SELECT_ALL) this.sendIme({action: 'selectAll', session: 0});
    });
    this.imeController.on('setPreviewText', (value: string, range: inputMethod.Range) => this.sendIme({
      action: 'preview', session: 0, text: value, start: range.start, end: range.end
    }));
    this.imeController.on('finishTextPreview', () => this.sendIme({action: 'finishPreview', session: 0}));
    this.imeController.on('sendKeyboardStatus', (status: inputMethod.KeyboardStatus) => {
      if (status === inputMethod.KeyboardStatus.HIDE && this.imeAttached && !this.imeChanging) {
        this.sendIme({action: 'hide', session: 0});
      }
    });
    // Keep account identifiers and codes out of IME surrounding-text queries.
    this.imeController.on('getLeftTextOfCursor', (_length: number): string => '');
    this.imeController.on('getRightTextOfCursor', (_length: number): string => '');
    this.imeController.on('getTextIndexAtCursor', (): number => this.imeState?.end ?? 0);
    this.imeEventsRegistered = true;
  }

  private unregisterGuestImeEvents(): void {
    if (!this.imeEventsRegistered) return;
    this.imeEventsRegistered = false;
    this.imeController.off('insertText');
    this.imeController.off('deleteLeft');
    this.imeController.off('deleteRight');
    this.imeController.off('selectByRange');
    this.imeController.off('moveCursor');
    this.imeController.off('selectByMovement');
    this.imeController.off('sendFunctionKey');
    this.imeController.off('handleExtendAction');
    this.imeController.off('setPreviewText');
    this.imeController.off('finishTextPreview');
    this.imeController.off('sendKeyboardStatus');
    this.imeController.off('getLeftTextOfCursor');
    this.imeController.off('getRightTextOfCursor');
    this.imeController.off('getTextIndexAtCursor');
  }

  private sendIme(command: GuestImeCommand): void {
    if (!this.imeConnected || !this.imeState?.visible) return;
    command.session = this.imeState.session;
    if (this.imePending.length >= 64) return;
    this.imePending.push(JSON.stringify(command));
    this.flushIme();
  }

  private flushIme(): void {
    while (this.imePending.length > 0) {
      if (!streamprobe.sendGuestIme(this.imePending[0])) return;
      this.imePending.shift();
    }
  }

  private imeTextType(state: GuestImeState): inputMethod.TextInputType {
    const type = state.inputType ?? 1;
    const kind = type & 0x0f;
    const variation = type & 0xff0;
    if (state.secure) return kind === 2 ? inputMethod.TextInputType.NUMBER_PASSWORD : inputMethod.TextInputType.VISIBLE_PASSWORD;
    if (kind === 2) return (type & 0x2000) !== 0 ? inputMethod.TextInputType.NUMBER_DECIMAL : inputMethod.TextInputType.NUMBER;
    if (kind === 3) return inputMethod.TextInputType.PHONE;
    if (kind === 4) return inputMethod.TextInputType.DATETIME;
    if (variation === 0x20 || variation === 0xd0) return inputMethod.TextInputType.EMAIL_ADDRESS;
    if (variation === 0x10) return inputMethod.TextInputType.URL;
    if ((type & 0x20000) !== 0) return inputMethod.TextInputType.MULTILINE;
    return inputMethod.TextInputType.TEXT;
  }

  private imeEnterType(state: GuestImeState): inputMethod.EnterKeyType {
    switch ((state.imeOptions ?? 0) & 0xff) {
      case 2: return inputMethod.EnterKeyType.GO;
      case 3: return inputMethod.EnterKeyType.SEARCH;
      case 4: return inputMethod.EnterKeyType.SEND;
      case 5: return inputMethod.EnterKeyType.NEXT;
      case 6: return inputMethod.EnterKeyType.DONE;
      case 7: return inputMethod.EnterKeyType.PREVIOUS;
      default: return inputMethod.EnterKeyType.DONE;
    }
  }

  private async applyGuestImeState(state: GuestImeState): Promise<void> {
    const previous = this.imeState;
    this.imeState = state;
    if (!state.visible) {
      this.imePending = [];
      if (this.imeAttached) {
        this.imeChanging = true;
        try { this.unregisterGuestImeEvents(); } catch (_error) {}
        try { await this.imeController.detach(); } catch (_error) {}
        this.imeAttached = false;
        this.imeChanging = false;
      }
      return;
    }
    if (!this.imeAttached || !previous || previous.session !== state.session || !previous.visible) {
      this.imeChanging = true;
      try {
        if (this.imeAttached) {
          this.unregisterGuestImeEvents();
          await this.imeController.detach();
        }
        this.imeAttached = false;
        const config: inputMethod.TextConfig = {
          inputAttribute: {textInputType: this.imeTextType(state), enterKeyType: this.imeEnterType(state)},
          selection: {start: state.start ?? 0, end: state.end ?? 0}, newEditBox: true
        };
        await this.imeController.attachWithUIContext(this.getUIContext(), config,
          {showKeyboard: true, requestKeyboardReason: inputMethod.RequestKeyboardReason.TOUCH});
        this.imeAttached = true;
        this.registerGuestImeEvents();
        hilog.info(0, 'A2ohCloudLaunch', 'HOST_GUEST_IME_ATTACHED session=%{public}d', state.session);
      } catch (_error) {
        hilog.warn(0, 'A2ohCloudLaunch', 'HOST_GUEST_IME_ATTACH_FAILED session=%{public}d', state.session);
        this.sendIme({action: 'hide', session: 0});
      } finally { this.imeChanging = false; }
    }
    if (this.imeAttached) {
      try {
        const start = state.start ?? 0;
        const end = state.end ?? 0;
        await this.imeController.changeSelection('', start, end);
      } catch (_error) {}
    }
  }

  private postBrowserEvent(event: BrowserPacket): void {
    if (!this.imeConnected || (!this.browserOpen && event.web !== 'probeReady' && event.web !== 'cookieResult')) return;
    if (this.imePending.length >= 64) {
      hilog.warn(0, 'A2ohCloudLaunch', 'HOST_WEB_CHANNEL_FULL');
      return;
    }
    this.imePending.push(JSON.stringify(event));
    this.flushIme();
  }

  // Same incognito store as the packaged Web component. Only the authenticated
  // guest socket can issue these requests, never the page's JS interface.
  private cookieRequest(packet: BrowserPacket): void {
    const result: BrowserPacket = { web: 'cookieResult', id: 0, ticket: packet.ticket, ok: false };
    try {
      const url: string = packet.origin ?? '';
      switch (packet.operation) {
        case 'policy':
          webview.WebCookieManager.putAcceptCookieEnabled(packet.enabled === true);
          break;
        case 'set':
          if (!/^https?:\/\//i.test(url) || packet.value === undefined) throw new Error('Invalid cookie request');
          webview.WebCookieManager.configCookieSync(url, packet.value, true, true);
          break;
        case 'get':
          if (!/^https?:\/\//i.test(url)) throw new Error('Invalid cookie request');
          const value: string = webview.WebCookieManager.fetchCookieSync(url, true);
          if (value.length > 0) result.value = value;
          break;
        case 'has':
          result.present = webview.WebCookieManager.existCookie(true);
          break;
        case 'clear':
          result.present = webview.WebCookieManager.existCookie(true);
          webview.WebCookieManager.clearAllCookiesSync(true);
          break;
        case 'session':
          result.present = webview.WebCookieManager.existCookie(true);
          webview.WebCookieManager.clearSessionCookieSync();
          break;
        default: throw new Error('Unsupported cookie operation');
      }
      result.ok = true;
    } catch (_error) {
      hilog.warn(0, 'A2ohCloudLaunch', 'HOST_WEB_COOKIE_FAILED');
    }
    this.postBrowserEvent(result);
  }

  private async receiveBrowserEvent(event: BrowserPacket): Promise<void> {
    if (event.web === 'cookie') {
      this.cookieRequest(event);
      return;
    }
    if (event.web === 'probe') {
      if (!this.browserOpen) this.checkBrowser = true;
      return;
    }
    if (event.web === 'open') {
      this.checkBrowser = false;
      if (this.imeAttached) await this.applyGuestImeState({session: this.imeState?.session ?? 0, visible: false});
      this.webScripts = event.scripts === true;
      this.webStorage = event.storage === true;
      this.browserStatus = '正在打开安全验证';
    }
    await this.browser.accept(event);
    if (event.web === 'open') this.browserOpen = true;
    if (event.web === 'close') this.browserOpen = false;
  }

  private async pollGuestIme(root: string, pid: number): Promise<void> {
    if (!streamprobe.connectGuestIme(root + '/guest-ime-' + pid, pid)) {
      if (this.imeConnected) this.releaseGuestIme();
      return;
    }
    if (!this.imeConnected) {
      this.imeConnected = true;
      streamprobe.sendGuestIme(JSON.stringify({action: 'sync', session: 0}));
    }
    this.flushIme();
    for (let i = 0; i < 16; i++) {
      const packet = streamprobe.readGuestIme();
      if (!packet) break;
      try {
        const value = JSON.parse(packet) as BrowserPacket;
        if (value.web) await this.receiveBrowserEvent(value);
        else await this.applyGuestImeState(JSON.parse(packet) as GuestImeState);
      }
      catch (_error) { hilog.warn(0, 'A2ohCloudLaunch', 'HOST_GUEST_IME_STATE_ERROR'); }
    }
  }

  private releaseGuestIme(): void {
    this.checkBrowser = false;
    this.browser.close();
    this.browserOpen = false;
    streamprobe.closeGuestIme();
    this.imeConnected = false;
    this.imePending = [];
    this.imeState = undefined;
    if (this.imeAttached) {
      try { this.unregisterGuestImeEvents(); } catch (_error) {}
      this.imeAttached = false;
      this.imeController.detach().catch(() => {});
    }
  }

  private async refreshGuestNetwork(root: string): Promise<void> {
    if (this.networkRefreshing) return;
    this.networkRefreshing = true;
    this.networkRefreshTime = Date.now();
    const state: GuestNetworkState = {available: false, validated: false, metered: true, bearer: 'unknown'};
    try {
      const handle = await connection.getDefaultNet();
      if (handle.netId > 0) {
        const caps = await connection.getNetCapabilities(handle);
        const capabilities = caps.networkCap ?? [];
        state.downKbps = caps.linkDownBandwidthKbps;
        state.upKbps = caps.linkUpBandwidthKbps;
        state.available = capabilities.includes(connection.NetCap.NET_CAPABILITY_INTERNET);
        state.validated = capabilities.includes(connection.NetCap.NET_CAPABILITY_VALIDATED);
        state.metered = !capabilities.includes(connection.NetCap.NET_CAPABILITY_NOT_METERED);
        state.bearer = caps.bearerTypes.includes(connection.NetBearType.BEARER_WIFI) ? 'wifi' :
          caps.bearerTypes.includes(connection.NetBearType.BEARER_CELLULAR) ? 'cellular' :
          caps.bearerTypes.includes(connection.NetBearType.BEARER_ETHERNET) ? 'ethernet' : 'unknown';
      }
    } catch (_error) { hilog.warn(0, 'A2ohCloudLaunch', 'HOST_NETWORK_QUERY_FAILED'); }
    try {
      const temp = root + '/host-network.tmp';
      const file = fileIo.openSync(temp, fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY);
      try { fileIo.writeSync(file.fd, JSON.stringify(state)); } finally { fileIo.closeSync(file); }
      fileIo.renameSync(temp, root + '/host-network.json');
    } catch (_error) { hilog.warn(0, 'A2ohCloudLaunch', 'HOST_NETWORK_STATE_WRITE_FAILED'); }
    this.networkRefreshing = false;
  }

  private requestGuestStop(): void {
    if (!this.guestActive || this.guestPid <= 0 || this.guestStopRequested) return;
    try {
      const file = fileIo.openSync(this.guestRoot + '/guest-stop-' + this.guestPid,
        fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY);
      fileIo.closeSync(file);
      this.guestStopRequested = true;
    } catch (error) {
      hilog.error(0, 'A2ohCloudLaunch', 'HOST_GUEST_STOP_FAILED %{public}s', String(error));
    }
  }

  private async startCloudGuest(root: string): Promise<number> {
    // Surface creation is asynchronous and resource preparation can finish first.
    for (let attempt=0; !this.guestSurfaceId && attempt<50; ++attempt) {
      await new Promise<void>((resolve: () => void) => { setTimeout(resolve, 20); });
    }
    if (this.useDirectVideo && this.guestSurfaceId && streamprobe.startCloudSurface(this.guestSurfaceId, root)) {
      for (let attempt=0; attempt<600; ++attempt) {
        const child = streamprobe.cloudSurfacePid();
        if (child>0) {
          this.surfaceConnected = true;
          return child;
        }
        if (child<0) break;
        await new Promise<void>((resolve: () => void) => { setTimeout(resolve, 25); });
      }
      // Do not run a second authenticated client after an ambiguous IPC result.
      throw new Error('Guest video window transfer failed');
    }
    hilog.warn(0, 'StreamProbe', 'GUEST_VIDEO_SOFTWARE_FALLBACK');
    return childProcessManager.startNativeChildProcess('liba2ohprobe_runner.so:RunCloudStartupDiagnostic',
      { entryParams: root });
  }

  private async launchGame(): Promise<void> {
    const tag = 'A2ohCloudLaunch';
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const root = context.filesDir + '/a2oh-cloud-probe';
      if (!fileIo.accessSync(root)) {
        fileIo.mkdirSync(root, true);
      }
      const files: string[] = [
        'core-oj.jar', 'core-libart.jar', 'okhttp.jar', 'bouncycastle.jar',
        'apache-xml.jar', 'core-icu4j.jar',

        'framework.jar',
        'ext.jar',
        'telephony-common.jar',
        'voip-common.jar',
        'ims-common.jar',
        'framework-atb-backward-compatibility.jar',
        'conscrypt.jar',
        'updatable-media.jar',
        'framework-mediaprovider.jar',
        'framework-statsd.jar',
        'framework-permission.jar',
        'framework-sdkextensions.jar',
        'framework-wifi.jar',
        'framework-tethering.jar',
        'framework-probe.apk', 'framework-res.apk', 'resource-audit.dex', 'guest-build.prop',
        'cloud-manifest.json', 'guest-ca-roots.json'
      ];
      this.guestActive = true;
      this.guestStopRequested = false;
      this.guestRoot = root;
      for (const name of fileIo.listFileSync(root)) {
        if (/^guest-(touch|stop|exited|ime)-[0-9]+$/.test(name)) fileIo.unlinkSync(root + '/' + name);
      }
      this.guestGeneration += 1;
      this.guestPid = 0;
      this.shownVideo = false;
      this.surfaceConnected = false;
      this.guestVideo = new GuestVideoRect();
      this.guestAuditPid = 0;
      this.guestFrameNumber = 0;
      this.guestTouchSequence = 0;
      this.closeTouchWriter();
      this.guestTouchIds.clear();
      this.setGuestZoom(1);
      this.releaseGuestIme();
      await this.refreshGuestNetwork(root);
      const previousFrame = this.guestFrame;
      this.guestFrame = undefined;
      if (previousFrame) await previousFrame.release();
      for (const suffix of ['rgba', 'pending', 'tmp']) {
        const file = root + '/window-frame.' + suffix;
        if (fileIo.accessSync(file)) fileIo.unlinkSync(file);
      }
      for (const name of files) {
        const resource = 'a2oh/' + name;
        const bytes = await context.resourceManager.getRawFileContent(resource);
        const file = fileIo.openSync(root + '/' + name,
          fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY);
        try {
          const contents = bytes.byteOffset === 0 && bytes.byteLength === bytes.buffer.byteLength ?
            bytes.buffer : bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + bytes.byteLength);
          const written = fileIo.writeSync(file.fd, contents);
          if (written !== bytes.byteLength) {
            hilog.error(0, tag, 'ART_BOOT_FILE_INCOMPLETE %{public}s', name);
            throw new Error('Incomplete runtime asset');
          }
        } finally {
          fileIo.closeSync(file);
        }
      }
      this.installGuestCaRoots(root);
      const pid = await this.startCloudGuest(root);
      hilog.info(0, tag, 'ART_NATIVE_CHILD_STARTED pid=%{public}d', pid);
      this.guestPid = pid;
      try {
        const touchFile = fileIo.openSync(root + '/guest-touch-' + pid,
          fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY);
        fileIo.closeSync(touchFile);
      } catch (_) {
        // The first gesture also creates this file. Keep tracking the running child.
        hilog.warn(0, tag, 'TOUCH_QUEUE_INIT_FAILED');
      }
      this.readGuestFrame(root, pid, this.guestGeneration);
    } catch (error) {
      hilog.error(0, tag, 'ART_PREPARE_FAILED');
      throw new Error('Unable to prepare guest');
    }
  }
  private installGuestCaRoots(root: string): void {
    const folder = root + '/etc/security/cacerts';
    if (!fileIo.accessSync(folder)) fileIo.mkdirSync(folder, true);
    const bundle = JSON.parse(fileIo.readTextSync(root + '/guest-ca-roots.json')) as GuestCaBundle;
    if (bundle.roots.length === 0) throw new Error('Missing guest CA trust store');
    const active = new Set<string>();
    for (const cert of bundle.roots) {
      if (!/^[0-9a-f]{8}\.\d+$/.test(cert.name) || !cert.pem.startsWith('-----BEGIN CERTIFICATE-----') ||
        active.has(cert.name)) throw new Error('Invalid guest CA record');
      active.add(cert.name);
      const path = folder + '/' + cert.name;
      const temporary = path + '.pending';
      const file = fileIo.openSync(temporary, fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC | fileIo.OpenMode.WRITE_ONLY);
      try {
        if (fileIo.writeSync(file.fd, cert.pem) !== cert.pem.length) throw new Error('Incomplete guest CA certificate');
      } finally { fileIo.closeSync(file); }
      fileIo.renameSync(temporary, path);
    }
    for (const name of fileIo.listFileSync(folder)) {
      if (/^[0-9a-f]{8}\.\d+$/.test(name) && !active.has(name)) fileIo.unlinkSync(folder + '/' + name);
    }
    hilog.info(0, 'A2ohCloudLaunch', 'HOST_GUEST_CA_STORE_READY roots=%{public}d', active.size);
  }

  private async readGuestFrame(root: string, pid: number, generation: number): Promise<void> {
    if (generation !== this.guestGeneration) return;
    if (fileIo.accessSync(root + '/guest-exited-' + pid) || !streamprobe.guestProcessAlive(pid)) {
      this.finishGuest();
      hilog.info(0, 'A2ohCloudLaunch', 'HOST_GUEST_EXITED pid=%{public}d', pid);
      return;
    }
    try {
      await this.pollGuestIme(root, pid);
      if (Date.now() - this.networkRefreshTime > 3000) this.refreshGuestNetwork(root);
      if (this.guestAuditPid !== pid) {
        try { await this.auditGuestFrameImport(root, pid, generation); }
        catch (error) { hilog.warn(0, 'A2ohCloudLaunch', 'HOST_WINDOW_FRAME_IMPORT_AUDIT_ERROR %{public}s', String(error)); }
      }
      const path = root + '/window-frame.rgba';
      if (fileIo.accessSync(path)) {
        const fd = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY);
        let rgba: ArrayBuffer | undefined = undefined;
        let width = 0;
        let height = 0;
        let pixelWidth = 0;
        let pixelHeight = 0;
        let frame = 0;
        let video = new GuestVideoRect();
        try {
          // The guest publishes by rename. Read both chunks from the same open file.
          const header = new ArrayBuffer(20);
          if (fileIo.readSync(fd.fd, header) !== 20) throw new Error('Incomplete guest frame header');
          const info = new DataView(header);
          width = info.getUint32(4, true);
          height = info.getUint32(8, true);
          frame = info.getUint32(16, true);
          const magic = info.getUint32(0, true);
          if ((magic === 0x31465747 || magic === 0x32465747 || magic === 0x33465747) && info.getUint32(12, true) === pid &&
            frame > this.guestFrameNumber && width > 0 && height > 0 && width <= 4096 && height <= 4096) {
            let headerLength = 20;
            pixelWidth = width;
            pixelHeight = height;
            if (magic === 0x32465747 || magic === 0x33465747) {
              const extent = new ArrayBuffer(8);
              if (fileIo.readSync(fd.fd, extent) !== 8) throw new Error('Incomplete video size');
              const dimensions = new DataView(extent);
              pixelWidth = dimensions.getUint32(0, true);
              pixelHeight = dimensions.getUint32(4, true);
              headerLength += 8;
              if (pixelWidth < 1 || pixelHeight < 1 || pixelWidth > width || pixelHeight > height ||
                Math.abs(pixelWidth * height - pixelHeight * width) > Math.max(width, height)) {
                throw new Error('Invalid video extent');
              }
            }
            // V3: one atomic snapshot of UI, guest dimensions, video placement and ancestor clip.
            if (magic === 0x33465747) {
              const fields = new ArrayBuffer(32);
              if (fileIo.readSync(fd.fd, fields) !== 32) throw new Error('Incomplete video placement');
              const rect = new DataView(fields);
              video = new GuestVideoRect(rect.getInt32(0,true), rect.getInt32(4,true),
                rect.getInt32(8,true), rect.getInt32(12,true), rect.getInt32(16,true), rect.getInt32(20,true),
                rect.getInt32(24,true), rect.getInt32(28,true));
              if (video.width < 1 || video.height < 1 || video.width > 16384 || video.height > 16384 ||
                video.left < 0 || video.top < 0 || video.right > width || video.bottom > height ||
                video.right <= video.left || video.bottom <= video.top) throw new Error('Invalid video placement');
              headerLength += 32;
            }
            const length = pixelWidth * pixelHeight * 4;
            if (fileIo.statSync(fd.fd).size !== headerLength + length) throw new Error('Invalid guest frame length');
            rgba = new ArrayBuffer(length);
            if (fileIo.readSync(fd.fd, rgba) !== length) throw new Error('Incomplete guest frame');
          }
        } finally {
          fileIo.closeSync(fd);
        }
        if (rgba !== undefined) {
          const pixels = await image.createPixelMap(rgba, {
            size: { width: pixelWidth, height: pixelHeight }, srcPixelFormat: image.PixelMapFormat.RGBA_8888,
            pixelFormat: image.PixelMapFormat.RGBA_8888, alphaType: image.AlphaType.PREMUL
          });
          if (generation !== this.guestGeneration) { await pixels.release(); return; }
          const firstImport = this.guestFrameNumber === 0;
          const previous = this.guestFrame;
          this.guestFrameNumber = frame;
          this.guestWidth = width;
          this.guestHeight = height;
          this.guestVideo = video;
          this.guestFrame = pixels;
          if (this.shownVideo !== (video.width > 0)) {
            this.shownVideo = video.width > 0;
            hilog.info(0, 'CloudVideo', this.shownVideo ? 'VIDEO_OVERLAY_VISIBLE' : 'VIDEO_OVERLAY_HIDDEN');
          }
          if (previous) await previous.release();
          if (firstImport || frame % 60 === 0) {
            hilog.info(0, 'A2ohCloudLaunch', 'HOST_GUEST_FRAME_IMPORTED');
          }
        }
      }
    } catch (error) {
      hilog.warn(0, 'A2ohCloudLaunch', 'HOST_GUEST_FRAME_FAILED %{public}s', String(error));
    }
    if (fileIo.accessSync(root + '/guest-exited-' + pid) || !streamprobe.guestProcessAlive(pid)) {
      this.finishGuest();
      hilog.info(0, 'A2ohCloudLaunch', 'HOST_GUEST_EXITED pid=%{public}d', pid);
      return;
    }
    setTimeout(() => { this.readGuestFrame(root, pid, generation); }, 16);
  }

  private setGuestZoom(value: number): void {
    if (this.guestTouchIds.size > 0) return;
    this.guestZoom = value;
    this.panTouchId = -1;
    this.guestPanX = 0;
    this.guestPanY = 0;
  }

  // Reading mode is local to the host, including taps on login and game buttons.
  private moveGuestPreview(event: TouchEvent): void {
    if (event.type === TouchType.Cancel) {
      this.panTouchId = -1;
      return;
    }
    if (event.type === TouchType.Down && this.panTouchId < 0 && event.changedTouches.length > 0) {
      const anchor = event.changedTouches[0];
      this.panTouchId = anchor.id;
      this.panStartX = anchor.x - this.guestPanX;
      this.panStartY = anchor.y - this.guestPanY;
      return;
    }
    const touches = event.type === TouchType.Move ? event.touches : event.changedTouches;
    for (const point of touches) {
      if (point.id !== this.panTouchId) continue;
      if (event.type === TouchType.Up) {
        this.panTouchId = -1;
        return;
      }
      if (this.guestWidth <= 0 || this.guestHeight <= 0) return;
      const fit = this.guestFit();
      const limitX = Math.max(0, (this.guestWidth * fit * this.guestZoom - this.guestViewWidth) / 2);
      const limitY = Math.max(0, (this.guestHeight * fit * this.guestZoom - this.guestViewHeight) / 2);
      this.guestPanX = Math.max(-limitX, Math.min(limitX, point.x - this.panStartX));
      this.guestPanY = Math.max(-limitY, Math.min(limitY, point.y - this.panStartY));
    }
  }


  private closeTouchWriter(): void {
    const writer = this.guestTouchWriter;
    this.guestTouchWriter = undefined;
    if (writer !== undefined) {
      try { fileIo.closeSync(writer); } catch (_) { hilog.warn(0, 'StreamProbe', 'HOST_GUEST_TOUCH_CLOSE_FAILED'); }
    }
  }

  private forwardGuestTouch(event: TouchEvent): void {
    if (!this.guestActive || this.guestPid <= 0 || this.guestWidth <= 0 || this.guestHeight <= 0 ||
      this.guestViewWidth <= 0 || this.guestViewHeight <= 0) return;
    const scale = this.guestFit();
    const left = (this.guestViewWidth - this.guestWidth * scale) / 2;
    const top = (this.guestViewHeight - this.guestHeight * scale) / 2;
    const action = event.type === TouchType.Down ? 'down' : event.type === TouchType.Up ? 'up' :
      event.type === TouchType.Move ? 'move' : 'cancel';
    const points: GuestTouchPoint[] = [];
    const source = action === 'move' ? event.touches : event.changedTouches;
    for (const point of source) {
      const x = (point.x - left) / scale;
      const y = (point.y - top) / scale;
      if (action === 'down') {
        if (x < 0 || y < 0 || x >= this.guestWidth || y >= this.guestHeight) continue;
        this.guestTouchIds.add(point.id);
      }
      if (!this.guestTouchIds.has(point.id)) continue;
      points.push({ id: point.id, x: x, y: y });
      if (action === 'up') this.guestTouchIds.delete(point.id);
    }
    if (action === 'cancel') this.guestTouchIds.clear();
    if (points.length === 0 && action !== 'cancel') return;
    const packet: GuestTouchPacket = { seq: ++this.guestTouchSequence, action: action, points: points };
    const data = JSON.stringify(packet) + '\n';
    try {
      // One append stream per gesture. Keep multi-pointer event ordering intact.
      if (this.guestTouchWriter === undefined) {
        this.guestTouchWriter = fileIo.openSync(this.guestRoot + '/guest-touch-' + this.guestPid,
          fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.APPEND);
      }
      fileIo.writeSync(this.guestTouchWriter.fd, data);
    } catch (_) {
      this.closeTouchWriter();
      hilog.error(0, 'StreamProbe', 'HOST_GUEST_TOUCH_FAILED');
    }
    if (this.guestTouchIds.size === 0) this.closeTouchWriter();
  }

  private async auditGuestFrameImport(root: string, pid: number, generation: number): Promise<void> {
    const path = root + '/window-audit.pending';
    if (!fileIo.accessSync(path)) return;
    const buffer = new ArrayBuffer(20 + 16 * 12 * 4);
    const file = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY);
    try {
      if (fileIo.statSync(file.fd).size !== buffer.byteLength ||
        fileIo.readSync(file.fd, buffer) !== buffer.byteLength) return;
    } finally { fileIo.closeSync(file); }
    const head = new DataView(buffer);
    if (head.getUint32(0, true) !== 0x31465747 || head.getUint32(4, true) !== 16 ||
      head.getUint32(8, true) !== 12 || head.getUint32(12, true) !== pid) return;
    // The guest posts the root pattern, then a child layer, then the deferred hide.
    // Import only the final synthetic frame after the transaction has taken effect.
    if (head.getUint32(16, true) !== 3) return;
    const map = await image.createPixelMap(buffer.slice(20), {
      size: { width: 16, height: 12 }, srcPixelFormat: image.PixelMapFormat.RGBA_8888,
      pixelFormat: image.PixelMapFormat.RGBA_8888, alphaType: image.AlphaType.PREMUL
    });
    try {
      const copy = new ArrayBuffer(16 * 12 * 4);
      await map.readPixelsToBuffer(copy);
      const pixels = new DataView(copy);
      for (let y = 0; y < 12; y++) {
        for (let x = 0; x < 16; x++) {
          if (pixels.getUint32((y * 16 + x) * 4) !== 0x102030ff) throw new Error('Host guest frame pixel mismatch');
        }
      }
      if (generation === this.guestGeneration) {
        this.guestAuditPid = pid;
        hilog.info(0, 'A2ohCloudLaunch', 'HOST_WINDOW_FRAME_IMPORT_AUDIT_PASS pid=%{public}d pixels=192', pid);
      }
    } finally { await map.release(); }
  }


  private guestFit(): number {
    if (!this.guestWidth || !this.guestHeight || !this.guestViewWidth || !this.guestViewHeight) return 1;
    return Math.min(this.guestViewWidth / this.guestWidth, this.guestViewHeight / this.guestHeight);
  }

  @Builder
  private guestDisplay() {
    Stack({alignContent: Alignment.Center}) {
      Stack({alignContent: Alignment.TopStart}) {
        // Keep the producer mounted behind opaque UI even during queueing and popups.
        Stack({alignContent: Alignment.TopStart}) {
          XComponent({ id: 'guestVideoSurface', type: XComponentType.SURFACE, controller: this.guestSurface })
            .width(this.guestVideo.width > 0 ? this.guestVideo.width * this.guestFit() : '100%')
            .height(this.guestVideo.height > 0 ? this.guestVideo.height * this.guestFit() : '100%')
            .position({x: (this.guestVideo.x - this.guestVideo.left) * this.guestFit(),
              y: (this.guestVideo.y - this.guestVideo.top) * this.guestFit()})
            .backgroundColor(Color.Black).hitTestBehavior(HitTestMode.None)
        }
        .width(this.guestVideo.width > 0 ? (this.guestVideo.right-this.guestVideo.left) * this.guestFit() : '100%')
        .height(this.guestVideo.height > 0 ? (this.guestVideo.bottom-this.guestVideo.top) * this.guestFit() : '100%')
        .position({x: this.guestVideo.left * this.guestFit(), y: this.guestVideo.top * this.guestFit()})
        .clip(true).hitTestBehavior(HitTestMode.None)
        if (!this.guestVideo.width) {
          Column().width('100%').height('100%').backgroundColor(Color.Black).hitTestBehavior(HitTestMode.None)
        }
        if (this.guestFrame) {
          Image(this.guestFrame).objectFit(ImageFit.Fill).width('100%').height('100%')
            .hitTestBehavior(HitTestMode.None)
        }
      }
      .width(this.guestWidth > 0 ? this.guestWidth * this.guestFit() : '100%')
      .height(this.guestHeight > 0 ? this.guestHeight * this.guestFit() : '100%')
      .clip(true)
      .scale({x: this.guestZoom, y: this.guestZoom})
      .translate({x: this.guestPanX, y: this.guestPanY})
    }
    .layoutWeight(1).width('100%').clip(true).backgroundColor(Color.Black)
    .onAreaChange((_oldArea: Area, newArea: Area) => {
      this.guestViewWidth = Number(newArea.width);
      this.guestViewHeight = Number(newArea.height);
      this.guestPanX = 0;
      this.guestPanY = 0;
    })
    .onTouch((event: TouchEvent) => {
      if (this.guestZoom > 1) this.moveGuestPreview(event);
      else this.forwardGuestTouch(event);
    })
  }

  private packages(): GamePackage {
    return new GamePackage(this.getUIContext().getHostContext() as common.UIAbilityContext);
  }

  private async inspectPackage(): Promise<void> {
    this.notice = '检查中…';
    const result = await this.packages().check();
    this.ready = result === PackageResult.Valid;
    this.notice = this.packageMessage(result);
    this.processing = false;
  }

  private packageMessage(result: PackageResult): string {
    if (result === PackageResult.Mismatch) return '校验失败，请选择官方 ' + APK_VERSION + ' 版 APK。';
    if (result === PackageResult.Unreadable) return '读取失败，请检查文件和剩余空间。';
    return '';
  }

  private async importPackage(): Promise<void> {
    if (this.processing || this.guestActive) return;
    this.processing = true;
    this.notice = '选择文件…';
    try {
      const context = this.getUIContext().getHostContext() as common.UIAbilityContext;
      const result = await this.packages().select(context, () => { this.notice = '校验中…'; });
      if (result === PackageResult.Valid) this.ready = true;
      this.notice = this.packageMessage(result);
    } catch (_) {
      this.notice = this.packageMessage(PackageResult.Unreadable);
    } finally {
      this.processing = false;
    }
  }

  private async enterGame(): Promise<void> {
    if (!this.ready || this.processing || this.guestActive) return;
    this.processing = true;
    this.notice = '校验中…';
    try {
      const result = await this.packages().check();
      if (result !== PackageResult.Valid) {
        this.ready = false;
        this.notice = this.packageMessage(result) || '安装包已移除，请重新选择。';
        return;
      }
      this.notice = '';
      await this.launchGame();
    } catch (_) {
      this.notice = '启动失败，请重试。';
      this.guestActive = false;
    } finally {
      this.processing = false;
    }
  }

  private finishGuest(): void {
    this.guestGeneration += 1;
    this.surfaceConnected = false;
    this.guestVideo = new GuestVideoRect();
    this.guestActive = false;
    this.guestPid = 0;
    this.closeTouchWriter();
    this.releaseGuestIme();
    if (!this.guestStopRequested) this.notice = '游戏已退出。';
    const last = this.guestFrame;
    this.guestFrame = undefined;
    if (last) last.release().catch(() => {});
    this.guestStopRequested = false;
  }

  private confirmStop(): void {
    if (this.guestStopRequested || this.guestPid <= 0) return;
    const generation = this.guestGeneration;
    this.getUIContext().showAlertDialog({
      title: '返回启动器？',
      message: '请先在游戏内结束云游戏，直接关闭客户端可能会继续计时。',
      primaryButton: { value: '继续游戏', action: () => {} },
      secondaryButton: { value: '返回启动器', action: () => {
        if (generation === this.guestGeneration) this.requestGuestStop();
      } }
    });
  }

  onBackPress(): boolean {
    if (this.browserOpen) { this.browser.back(); return true; }
    if (!this.guestActive) return false;
    if (this.guestZoom > 1) this.setGuestZoom(1);
    else this.confirmStop();
    return true;
  }

  // One fixed-size mark, independent of the display resolution and guest surface.
  private orbit: CanvasRenderingContext2D = new CanvasRenderingContext2D(new RenderingContextSettings(true));

  private drawOrbit(): void {
    const ctx = this.orbit;
    ctx.clearRect(0, 0, 280, 100);
    ctx.lineWidth = 1;
    ctx.strokeStyle = '#515151';
    ctx.beginPath();
    ctx.moveTo(0, 50.5);
    ctx.lineTo(81, 50.5);
    ctx.moveTo(199, 50.5);
    ctx.lineTo(280, 50.5);
    ctx.stroke();
    ctx.strokeStyle = '#9D9D9D';
    ctx.beginPath();
    ctx.ellipse(140, 50, 54, 13, -Math.PI / 6, 0, Math.PI * 2);
    ctx.stroke();
    ctx.fillStyle = '#101010';
    ctx.strokeStyle = '#F1F1F1';
    ctx.lineWidth = 1.6;
    ctx.beginPath();
    ctx.moveTo(140, 7);
    ctx.bezierCurveTo(144, 43, 145, 46, 174, 50);
    ctx.bezierCurveTo(145, 54, 144, 57, 140, 93);
    ctx.bezierCurveTo(136, 57, 135, 54, 106, 50);
    ctx.bezierCurveTo(135, 46, 136, 43, 140, 7);
    ctx.closePath();
    ctx.fill();
    ctx.stroke();
  }

  @Builder
  private launcher() {
    Scroll() {
      Column() {
        Canvas(this.orbit).width(280).height(100).onReady(() => this.drawOrbit())
          .hitTestBehavior(HitTestMode.None)
        Text('星轨云端').fontSize(this.compact ? 28 : 36).fontWeight(FontWeight.Medium)
          .letterSpacing(5).padding({left: 5}).fontColor('#F4F4F4')
          .margin({top: this.compact ? 4 : 12})
        Text('云·崩坏：星穹铁道  /  ' + APK_VERSION)
          .fontSize(14).fontColor('#A8A8A8').margin({top: 8, bottom: this.compact ? 18 : 34})
        Button({ type: ButtonType.Normal }) {
          Row({space: 10}) {
            if (this.processing) {
              LoadingProgress().width(18).height(18).color('#222222')
            }
            Text(this.processing ? this.notice : (this.ready ? '进入游戏' : '选择 APK 文件'))
              .fontSize(17).fontWeight(FontWeight.Medium).fontColor('#101010')
          }
        }
        .width('100%').height(this.compact ? 46 : 52).borderRadius(3).backgroundColor('#ECECEC')
        .enabled(!this.processing).onClick(() => {
          if (this.ready) this.enterGame();
          else this.importPackage();
        })
        if (!this.processing && this.notice.length > 0) {
          Text(this.notice).fontSize(14).fontColor('#D4D4D4').lineHeight(21)
            .textAlign(TextAlign.Center).margin({top: 12})
        }
        if (this.ready) {
          Row() {
            Button('更换 APK', {type: ButtonType.Normal})
              .fontSize(14).fontColor('#CDCDCD').backgroundColor(Color.Transparent)
              .padding({left: 0, right: 14}).height(44)
              .enabled(!this.processing).onClick(() => { this.importPackage(); })
            Blank()
            Text('视频直显').fontSize(14).fontColor('#CDCDCD').margin({right: 8})
            Toggle({ type: ToggleType.Switch, isOn: this.useDirectVideo })
              .selectedColor('#656565').switchPointColor('#F2F2F2')
              .enabled(!this.processing).onChange((value: boolean) => { this.useDirectVideo = value; })
          }.width('100%').margin({top: 8})
        }
      }.width('82%').constraintSize({maxWidth: 310}).padding({top: 20, bottom: 20})
    }
    .width('100%').height('100%').backgroundColor('#101010').scrollBar(BarState.Off)
    .onAreaChange((_old: Area, area: Area) => { this.compact = Number(area.height) < 440; })
  }

  build() {
    Stack() {
      if (this.guestActive) {
        Column() {
          this.guestDisplay()
          Row({space: 8}) {
            if (this.guestZoom > 1) {
              Button('恢复操作').backgroundColor('#262626').fontColor('#EEEEEE').borderRadius(4).onClick(() => this.setGuestZoom(1))
            }
            Button(this.guestZoom === 2 ? '放大 3×' : '放大 2×').backgroundColor('#262626').fontColor('#EEEEEE').borderRadius(4)
              .enabled(this.guestPid > 0)
              .onClick(() => this.setGuestZoom(this.guestZoom === 2 ? 3 : 2))
            Blank()
            Button(this.guestStopRequested ? '正在退出…' : '返回启动器').backgroundColor('#262626').fontColor('#EEEEEE').borderRadius(4)
              .enabled(this.guestPid > 0 && !this.guestStopRequested)
              .onClick(() => this.confirmStop())
          }.width('100%').padding({left: 12, right: 12, top: 4, bottom: 4})
        }.width('100%').height('100%').backgroundColor('#101010')
        if (!this.guestFrame) {
          Column({space: 14}) {
            LoadingProgress().color('#E8E8E8').width(38).height(38)
          }.hitTestBehavior(HitTestMode.None)
        }
      } else {
        this.launcher()
      }
      if (this.checkBrowser) {
        Web({ src: 'resource://rawfile/guest-web-check.html?probe=1', controller: this.checkController, incognitoMode: true })
          .width(1).height(1).hitTestBehavior(HitTestMode.None)
          .javaScriptAccess(true)
          .onPageEnd(() => {
            this.checkController.runJavaScript('document.title').then((state: string) => {
              if (state === 'guest-local-ready' || state === '"guest-local-ready"') {
                this.postBrowserEvent({web: 'probeReady', id: 0});
              } else hilog.warn(0, 'A2ohCloudLaunch', 'HOST_WEB_LOCAL_PROBE_MISMATCH');
            }).catch(() => {}).finally(() => { this.checkBrowser = false; });
          })
      }
      if (this.browserOpen) {
        Column() {
          Web({ src: this.browser.document(), controller: this.browser.controller, incognitoMode: true })
            .width('100%').layoutWeight(1)
            .javaScriptAccess(this.webScripts)
            .domStorageAccess(this.webStorage)
            .fileAccess(false)
            .javaScriptProxy({object: this.browser.jsInterface, name: 'JSInterface',
              methodList: ['gt4Notify'], controller: this.browser.controller})
            .onControllerAttached(() => this.browser.attached())
            .onLoadIntercept((event) => this.browser.intercept(event.data))
            .onPageBegin((event) => this.browser.started(event.url))
            .onPageEnd((event) => { this.browser.finished(event.url); this.browserStatus = ''; })
            .onErrorReceive((event) => {
              if (event.request.isMainFrame() && event.request.getRequestUrl() !== 'about:blank') {
                this.browserStatus = '验证页面加载失败，请返回后重试';
                this.browser.failed(event.error.getErrorCode());
              }
            })
          if (this.browserStatus.length > 0) { Text(this.browserStatus).fontColor(Color.White).fontSize(14) }
          Button('返回登录页').backgroundColor('#262626').fontColor('#EEEEEE').borderRadius(4).onClick(() => this.browser.back()).margin(8)
        }.width('100%').height('100%').backgroundColor('#101010')
      }
    }.width('100%').height('100%')
  }
}
