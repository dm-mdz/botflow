import { webview } from '@kit.ArkWeb';
import { BfArkHostProxy } from './OhosBootPayload';

/**
 * BF-1124: Isolated primary ArkWeb host component.
 * Holding `Web(...)` inside a dedicated child `@Component` with a one-time frozen `proxySpec`
 * ensures `Index.ets` `@State` transitions (`stageVisible`, `stageFullscreen`, `stageX/Y/W/H`,
 * `splashVisible`, `previewOpen`) NEVER re-evaluate `.javaScriptProxy(...)` or trigger Chromium
 * NWeb `native proxy object not found, name:BfArkHost`.
 */
@Component
export struct OhosPrimaryWebHost {
  srcUrl: string = '';
  appOrigin: string = '';
  controller: webview.WebviewController = new webview.WebviewController();
  arkProxy: BfArkHostProxy = new BfArkHostProxy(() => {});
  shimScript: string = '';
  @Prop webDarkMode: WebDarkMode = WebDarkMode.Auto;
  onAttached: () => void = () => {};
  onFcp: () => void = () => {};
  onPageEndCb: () => void = () => {};
  onRenderExitedCb: (reason: number) => void = () => {};
  onInterceptReq: (url: string) => WebResourceResponse | null = () => null;

  private proxySpec: JavaScriptProxy = {
    object: this.arkProxy,
    name: 'BfArkHost',
    methodList: ['postMessage'],
    controller: this.controller,
  };
  private docStartScripts: Array<ScriptItem> = [];

  aboutToAppear(): void {
    this.proxySpec = {
      object: this.arkProxy,
      name: 'BfArkHost',
      methodList: ['postMessage'],
      controller: this.controller,
    };
    this.docStartScripts = [{ script: this.shimScript, scriptRules: [this.appOrigin] }];
  }

  build() {
    Web({ src: this.srcUrl, controller: this.controller })
      .width('100%')
      .height('100%')
      .backgroundColor(Color.Transparent)
      .javaScriptAccess(true)
      .domStorageAccess(true)
      .fileAccess(false)
      .darkMode(this.webDarkMode)
      .keyboardAvoidMode(WebKeyboardAvoidMode.OVERLAYS_CONTENT)
      .javaScriptProxy(this.proxySpec)
      .javaScriptOnDocumentStart(this.docStartScripts)
      .onControllerAttached(() => {
        this.onAttached();
      })
      .onFirstContentfulPaint(() => {
        this.onFcp();
      })
      .onPageEnd(() => {
        this.onPageEndCb();
      })
      .onRenderExited((event) => {
        this.onRenderExitedCb(event?.renderExitReason ?? -1);
      })
      .onInterceptRequest((event) => {
        const url = event?.request?.getRequestUrl() ?? '';
        return this.onInterceptReq(url);
      })
  }
}
