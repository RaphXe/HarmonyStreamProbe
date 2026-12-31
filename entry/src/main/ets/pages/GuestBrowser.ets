import { webview } from '@kit.ArkWeb';
import { hilog } from '@kit.PerformanceAnalysisKit';

// Messages share the same app-private packet channel as the IME, with a
// separate lifetime. Never log a document suffix, script, or JS payload.
export interface BrowserPacket {
  web: string;
  id: number;
  suffix?: string;
  scripts?: boolean;
  storage?: boolean;
  source?: string;
  ticket?: number;
  reply?: boolean;
  value?: string;
  payload?: string;
  operation?: string;
  origin?: string;
  enabled?: boolean;
  ok?: boolean;
  present?: boolean;
}

const LOCAL_PAGE: string = 'resource://rawfile/gt4-index.html';

class PageInterface {
  private dispatch: (data: string) => void;

  constructor(dispatch: (data: string) => void) {
    this.dispatch = dispatch;
  }

  gt4Notify(data: string): void {
    if (typeof data === 'string' && data.length <= 12000) this.dispatch(data);
  }
}

export class GuestBrowser {
  controller: webview.WebviewController = new webview.WebviewController();
  jsInterface: PageInterface = new PageInterface((value: string) => {
    if (this.id > 0 && this.local(this.controller.getUrl())) {
      this.send({web: 'notify', id: this.id, payload: value});
    }
  });
  private send: (packet: BrowserPacket) => void;
  private id: number = 0;
  private ready: boolean = false;
  private pageReady: boolean = false;
  private timeout: number = -1;
  private url: string = '';
  private pending: BrowserPacket[] = [];

  constructor(send: (packet: BrowserPacket) => void) {
    this.send = send;
  }

  private local(url: string): boolean {
    return url.split(/[?#]/)[0] === LOCAL_PAGE;
  }

  document(): string { return this.url; }

  attached(): void {
    this.ready = true;
    hilog.info(0, 'A2ohCloudLaunch', 'HOST_WEB_ATTACHED');
  }

  intercept(request: WebResourceRequest): boolean {
    const url = request.getRequestUrl();
    if (url === 'about:blank') return false;
    if (request.isMainFrame()) {
      const allowed: boolean = this.local(url);
      if (!allowed) hilog.warn(0, 'A2ohCloudLaunch', 'HOST_WEB_BLOCKED_NAVIGATION');
      return !allowed;
    }
    return !url.startsWith('https://') && !url.startsWith('resource://rawfile/gt4') &&
      !url.startsWith('data:') && !url.startsWith('blob:');
  }

  started(url: string): void {
    hilog.info(0, 'A2ohCloudLaunch', 'HOST_WEB_BEGIN local=%{public}d', this.local(url) ? 1 : 0);
    if (this.id > 0 && this.local(url)) this.send({web: 'started', id: this.id});
  }

  async finished(url: string): Promise<void> {
    hilog.info(0, 'A2ohCloudLaunch', 'HOST_WEB_END local=%{public}d', this.local(url) ? 1 : 0);
    if (this.id < 1 || !this.local(url)) return;
    this.pageReady = true;
    clearTimeout(this.timeout);
    this.send({web: 'finished', id: this.id});
    const queued = this.pending;
    this.pending = [];
    for (let index = 0; index < queued.length; ++index) await this.execute(queued[index]);
  }

  failed(code: number): void {
    hilog.warn(0, 'A2ohCloudLaunch', 'HOST_WEB_FAILED code=%{public}d', code);
    clearTimeout(this.timeout);
    if (this.id > 0) this.send({web: 'failure', id: this.id});
  }

  back(): void {
    if (this.id > 0) this.send({web: 'back', id: this.id});
  }

  close(): void {
    clearTimeout(this.timeout);
    this.pageReady = false;
    this.id = 0;
    this.pending = [];
    this.url = '';
    this.ready = false;
  }

  private async execute(packet: BrowserPacket): Promise<void> {
    if (packet.id !== this.id || !this.local(this.controller.getUrl())) return;
    try {
      const value: string = await this.controller.runJavaScript(packet.source ?? '');
      if (packet.reply && this.id === packet.id) {
        this.send({web: 'result', id: packet.id, ticket: packet.ticket, value: value});
      }
    } catch (_error) {
      if (this.id === packet.id && packet.reply) this.send({web: 'result', id: packet.id, ticket: packet.ticket});
    }
  }

  async accept(packet: BrowserPacket): Promise<void> {
    if (packet.web === 'open') {
      const suffix = packet.suffix ?? '';
      if (suffix !== '' && !suffix.startsWith('?') && !suffix.startsWith('#')) return;
      this.id = packet.id;
      this.url = LOCAL_PAGE + suffix;
      this.pending = [];
      this.pageReady = false;
      clearTimeout(this.timeout);
      this.timeout = setTimeout(() => {
        if (this.id === packet.id && !this.pageReady) this.failed(-1);
      }, 20000);
      return;
    }
    if (packet.id !== this.id) return;
    if (packet.web === 'close') this.close();
    if (packet.web === 'stop' && this.ready) this.controller.stop();
    if (packet.web === 'evaluate') {
      if (!this.ready || !this.pageReady) this.pending.push(packet);
      else await this.execute(packet);
    }
  }
}
