import { batteryInfo } from '@kit.BasicServicesKit';
import { OhosDisplayInfo, OhosOrientationMode, OhosTouchMode } from './OhosRemoteDeskBridge';

export interface OhosResPreset {
  id: string;
  labelZh: string;
  labelEn: string;
  maxWidth: number;
  maxHeight: number;
}

const RES_PRESETS: Array<OhosResPreset> = [
  { id: 'auto', labelZh: '自适应', labelEn: 'Auto', maxWidth: 0, maxHeight: 0 },
  { id: '1080p', labelZh: '1080p', labelEn: '1080p', maxWidth: 1920, maxHeight: 1080 },
  { id: '2k', labelZh: '2K', labelEn: '2K', maxWidth: 2560, maxHeight: 1440 },
  { id: '4k', labelZh: '4K', labelEn: '4K', maxWidth: 3840, maxHeight: 2160 },
];
const FPS_PRESETS: Array<number> = [30, 60, 120];
const PILL_IDLE_DIM_MS: number = 3000;
const HUD_AUTO_COLLAPSE_MS: number = 6000;

/**
 * Native ArkUI Stage-2 Liquid-Glass HUD matching standalone Afar_C (`AFStreamHudController.m`
 * + `AFStreamShortcutBarController.m` + `AFStreamAudioOverlayView.m` + `AFStreamInputIme.m`).
 */
@Component
export struct OhosAfarHudOverlay {
  @Prop useChineseUI: boolean = true;
  @Prop isMacHost: boolean = true;
  @Prop audioDown: boolean = true;
  @Prop audioUp: boolean = false;
  @Prop audioUpAvailable: boolean = false;
  @Prop touchMode: OhosTouchMode = 'direct_mouse';
  @Prop orientationMode: OhosOrientationMode = 'auto';
  @Prop activeDisplayId: number = 0;
  @Prop activeMaxWidth: number = 0;
  @Prop activeMaxHeight: number = 0;
  @Prop activeFps: number = 60;
  @Prop displays: Array<OhosDisplayInfo> = [];
  @Prop metricsSummary: string = '';
  @Prop imeVisible: boolean = false;
  @Prop kbShifted: boolean = false;
  @Prop viewportW: number = 390;
  @Prop viewportH: number = 844;
  @Prop safeTop: number = 0;
  @Prop safeBottom: number = 0;

  onToggleIme: () => void = () => {};
  onToggleKbPan: () => void = () => {};
  onSendShortcut: (keys: string) => void = () => {};
  onPasteLocalClipboard: () => void = () => {};
  onSetAudio: (down: boolean, up: boolean) => void = () => {};
  onSelectDisplay: (displayId: number, maxW: number, maxH: number, fps: number) => void = () => {};
  onSetTouchMode: (mode: OhosTouchMode) => void = () => {};
  onToggleOrientation: () => void = () => {};
  onExitToMini: () => void = () => {};
  onDisconnect: () => void = () => {};
  onCommitImeText: (text: string) => void = () => {};
  onSendBackspace: () => void = () => {};
  onSendReturn: () => void = () => {};

  @State private expanded: boolean = false;
  @State private pillDimmed: boolean = false;
  @State private pillEdge: 'left' | 'right' | 'top' = 'right';
  @State private pillTopVp: number = 20;
  @State private activeOverlay: 'none' | 'audio' | 'quality' = 'none';
  @State private shortcutBarOpen: boolean = false;
  @State private shortcutX: number = 16;
  @State private shortcutY: number = 620;
  @State private batteryPct: number = -1;
  @State private batteryCharging: boolean = false;
  @State private liveImeBuffer: string = '';

  private dimTimer: number = -1;
  private collapseTimer: number = -1;
  private batteryTimer: number = -1;
  private dragStartY: number = 20;
  private scDragStartX: number = 16;
  private scDragStartY: number = 620;

  aboutToAppear(): void {
    this.pillTopVp = Math.max(16, this.safeTop + 12);
    this.shortcutY = Math.max(120, this.viewportH - this.safeBottom - 92);
    this.refreshBattery();
    this.armDimTimer();
    this.batteryTimer = setInterval(() => { this.refreshBattery(); }, 30000);
  }

  aboutToDisappear(): void {
    this.clearTimers();
    if (this.batteryTimer >= 0) { clearInterval(this.batteryTimer); this.batteryTimer = -1; }
  }

  private clearTimers(): void {
    if (this.dimTimer >= 0) { clearTimeout(this.dimTimer); this.dimTimer = -1; }
    if (this.collapseTimer >= 0) { clearTimeout(this.collapseTimer); this.collapseTimer = -1; }
  }

  private refreshBattery(): void {
    try {
      const soc = batteryInfo.batterySOC;
      if (soc >= 0 && soc <= 100) this.batteryPct = soc;
      const st = batteryInfo.chargingStatus;
      this.batteryCharging = st === batteryInfo.BatteryChargeState.ENABLE || st === batteryInfo.BatteryChargeState.FULL;
    } catch (_err) {}
  }

  private armDimTimer(): void {
    if (this.dimTimer >= 0) clearTimeout(this.dimTimer);
    if (this.expanded) return;
    this.dimTimer = setTimeout(() => { this.dimTimer = -1; if (!this.expanded) this.pillDimmed = true; }, PILL_IDLE_DIM_MS);
  }

  private armCollapseTimer(): void {
    if (this.collapseTimer >= 0) clearTimeout(this.collapseTimer);
    if (!this.expanded || this.activeOverlay !== 'none') return;
    this.collapseTimer = setTimeout(() => {
      this.collapseTimer = -1;
      if (this.activeOverlay === 'none') { this.expanded = false; this.pillDimmed = false; this.armDimTimer(); }
    }, HUD_AUTO_COLLAPSE_MS);
  }

  private expandCapsule(): void {
    this.clearTimers();
    this.pillDimmed = false;
    this.expanded = true;
    this.armCollapseTimer();
  }

  private collapseCapsule(): void {
    this.clearTimers();
    this.activeOverlay = 'none';
    this.expanded = false;
    this.pillDimmed = false;
    this.armDimTimer();
  }

  private touchModeLabel(): string {
    if (this.touchMode === 'trackpad') return this.useChineseUI ? '触控板' : 'Trackpad';
    if (this.touchMode === 'native_touch') return this.useChineseUI ? '原生触控' : 'Touch';
    return this.useChineseUI ? '直触鼠标' : 'Direct';
  }

  private nextTouchMode(): OhosTouchMode {
    if (this.touchMode === 'direct_mouse') return 'trackpad';
    if (this.touchMode === 'trackpad') return 'native_touch';
    return 'direct_mouse';
  }

  private modChord(key: string): string {
    return `${this.isMacHost ? 'Cmd' : 'Ctrl'}+${key}`;
  }

  @Builder
  private buildCapsuleBtn(label: string, active: boolean, danger: boolean, onTap: () => void) {
    Button(label)
      .height(28)
      .fontSize(11)
      .fontWeight(FontWeight.Medium)
      .fontColor(danger ? '#FFECEC' : (active ? '#FFE45C' : '#F2FFFFFF'))
      .backgroundColor(danger ? '#59FF4D4F' : (active ? '#33FFE45C' : '#17FFFFFF'))
      .borderRadius(14)
      .padding({ left: 8, right: 8 })
      .onClick(() => { onTap(); })
  }

  @Builder
  private buildAudioOverlay() {
    Column({ space: 10 }) {
      Row() {
        Text(this.useChineseUI ? '声音与麦克风' : 'Audio & Microphone')
          .fontSize(14).fontWeight(FontWeight.Medium).fontColor('#F5FFFFFF').layoutWeight(1)
        Button('×').width(28).height(28).padding(0).fontSize(14).fontColor('#CCFFFFFF').backgroundColor('#14FFFFFF')
          .borderRadius(14).onClick(() => { this.activeOverlay = 'none'; this.armCollapseTimer(); })
      }.width('100%')
      Row() {
        Text(this.useChineseUI ? '远端扬声器' : 'Host Speaker').fontSize(13).fontColor('#E6FFFFFF').layoutWeight(1)
        Toggle({ type: ToggleType.Switch, isOn: this.audioDown })
          .selectedColor('#34C759')
          .onChange((isOn: boolean) => { this.onSetAudio(isOn, this.audioUp); })
      }.width('100%')
      Row() {
        Text(this.useChineseUI ? '手机麦克风上行' : 'Phone Microphone')
          .fontSize(13).fontColor(this.audioUpAvailable ? '#E6FFFFFF' : '#66FFFFFF').layoutWeight(1)
        Toggle({ type: ToggleType.Switch, isOn: this.audioUp })
          .enabled(this.audioUpAvailable)
          .selectedColor('#34C759')
          .onChange((isOn: boolean) => { this.onSetAudio(this.audioDown, isOn); })
      }.width('100%')
    }
    .width(248)
    .padding(14)
    .borderRadius(16)
    .backgroundColor('#B8161820')
    .backdropBlur(20)
    .border({ width: 1, color: '#33FFFFFF' })
  }

  @Builder
  private buildQualityOverlay() {
    Column({ space: 10 }) {
      Row() {
        Text(this.useChineseUI ? '画质与显示器' : 'Quality & Display')
          .fontSize(14).fontWeight(FontWeight.Medium).fontColor('#F5FFFFFF').layoutWeight(1)
        Button('×').width(28).height(28).padding(0).fontSize(14).fontColor('#CCFFFFFF').backgroundColor('#14FFFFFF')
          .borderRadius(14).onClick(() => { this.activeOverlay = 'none'; this.armCollapseTimer(); })
      }.width('100%')
      Text(this.useChineseUI ? '分辨率' : 'Resolution').fontSize(11).fontColor('#A8FFFFFF').width('100%')
      Row({ space: 6 }) {
        ForEach(RES_PRESETS, (p: OhosResPreset) => {
          this.buildCapsuleBtn(
            this.useChineseUI ? p.labelZh : p.labelEn,
            this.activeMaxWidth === p.maxWidth && this.activeMaxHeight === p.maxHeight,
            false,
            () => { this.onSelectDisplay(this.activeDisplayId, p.maxWidth, p.maxHeight, this.activeFps || 60); },
          )
        }, (p: OhosResPreset) => p.id)
      }.width('100%')
      Text(this.useChineseUI ? '帧率' : 'Frame Rate').fontSize(11).fontColor('#A8FFFFFF').width('100%')
      Row({ space: 6 }) {
        ForEach(FPS_PRESETS, (fps: number) => {
          this.buildCapsuleBtn(
            `${fps} fps`,
            (this.activeFps || 60) === fps,
            false,
            () => { this.onSelectDisplay(this.activeDisplayId, this.activeMaxWidth, this.activeMaxHeight, fps); },
          )
        }, (fps: number) => `${fps}`)
      }.width('100%')
      if (this.displays.length > 1) {
        Text(this.useChineseUI ? '显示器' : 'Displays').fontSize(11).fontColor('#A8FFFFFF').width('100%')
        Row({ space: 6 }) {
          ForEach(this.displays, (d: OhosDisplayInfo) => {
            this.buildCapsuleBtn(
              d.name.length > 0 ? d.name : `#${d.displayId}`,
              d.displayId === this.activeDisplayId,
              false,
              () => { this.onSelectDisplay(d.displayId, d.width, d.height, this.activeFps || 60); },
            )
          }, (d: OhosDisplayInfo) => `${d.displayId}`)
        }.width('100%')
      }
      if (this.metricsSummary.length > 0) {
        Text(this.metricsSummary).fontSize(11).fontColor('#99FFFFFF').width('100%')
      }
    }
    .width(276)
    .padding(14)
    .borderRadius(16)
    .backgroundColor('#B8161820')
    .backdropBlur(20)
    .border({ width: 1, color: '#33FFFFFF' })
  }

  @Builder
  private buildFloatingShortcutBar() {
    Row({ space: 5 }) {
      Column().width(3).height(14).borderRadius(2).backgroundColor('#3DFFFFFF')
      Scroll() {
        Row({ space: 5 }) {
          this.buildCapsuleBtn(this.useChineseUI ? '复制' : 'Copy', false, false, () => { this.onSendShortcut(this.modChord('C')); })
          this.buildCapsuleBtn(this.useChineseUI ? '粘贴' : 'Paste', false, false, () => { this.onSendShortcut(this.modChord('V')); })
          this.buildCapsuleBtn(this.useChineseUI ? '贴手机' : 'Phone Paste', false, false, () => { this.onPasteLocalClipboard(); })
          this.buildCapsuleBtn(this.useChineseUI ? '全选' : 'All', false, false, () => { this.onSendShortcut(this.modChord('A')); })
          this.buildCapsuleBtn('Tab', false, false, () => { this.onSendShortcut('Tab'); })
          this.buildCapsuleBtn('Esc', false, false, () => { this.onSendShortcut('Escape'); })
          this.buildCapsuleBtn(this.useChineseUI ? '退格' : 'Bksp', false, false, () => { this.onSendBackspace(); })
          this.buildCapsuleBtn(this.useChineseUI ? '回车' : 'Return', false, false, () => { this.onSendReturn(); })
        }
      }
      .scrollable(ScrollDirection.Horizontal)
      .scrollBar(BarState.Off)
      .constraintSize({ maxWidth: Math.max(220, this.viewportW - 64) })
      Button('×').width(26).height(26).padding(0).fontSize(13).fontColor('#CCFFFFFF').backgroundColor('#14FFFFFF')
        .borderRadius(13).onClick(() => { this.shortcutBarOpen = false; })
    }
    .padding({ left: 8, right: 8, top: 5, bottom: 5 })
    .borderRadius(18)
    .backgroundColor('#B0161820')
    .backdropBlur(20)
    .border({ width: 1, color: '#33FFFFFF' })
    .position({ x: this.shortcutX, y: this.shortcutY })
    .gesture(
      PanGesture()
        .onActionStart(() => { this.scDragStartX = this.shortcutX; this.scDragStartY = this.shortcutY; })
        .onActionUpdate((ev: GestureEvent) => {
          this.shortcutX = Math.max(8, Math.min(Math.max(8, this.viewportW - 260), this.scDragStartX + ev.offsetX));
          this.shortcutY = Math.max(this.safeTop + 56, Math.min(Math.max(100, this.viewportH - this.safeBottom - 52), this.scDragStartY + ev.offsetY));
        }),
    )
  }

  @Builder
  private buildImeAccessoryBar() {
    Column({ space: 6 }) {
      Scroll() {
        Row({ space: 6 }) {
          this.buildCapsuleBtn(this.useChineseUI ? '粘贴' : 'Paste', false, false, () => { this.onSendShortcut(this.modChord('V')); })
          this.buildCapsuleBtn(this.useChineseUI ? '贴手机' : 'Phone Paste', false, false, () => { this.onPasteLocalClipboard(); })
          this.buildCapsuleBtn(this.useChineseUI ? '复制' : 'Copy', false, false, () => { this.onSendShortcut(this.modChord('C')); })
          this.buildCapsuleBtn(this.useChineseUI ? '全选' : 'All', false, false, () => { this.onSendShortcut(this.modChord('A')); })
          this.buildCapsuleBtn('Tab', false, false, () => { this.onSendShortcut('Tab'); })
          this.buildCapsuleBtn('Esc', false, false, () => { this.onSendShortcut('Escape'); })
          this.buildCapsuleBtn('Ctrl+C', false, false, () => { this.onSendShortcut('Ctrl+C'); })
          this.buildCapsuleBtn('←', false, false, () => { this.onSendShortcut('ArrowLeft'); })
          this.buildCapsuleBtn('↑', false, false, () => { this.onSendShortcut('ArrowUp'); })
          this.buildCapsuleBtn('↓', false, false, () => { this.onSendShortcut('ArrowDown'); })
          this.buildCapsuleBtn('→', false, false, () => { this.onSendShortcut('ArrowRight'); })
          this.buildCapsuleBtn(
            this.kbShifted ? (this.useChineseUI ? '复位' : 'Reset') : (this.useChineseUI ? '上移' : 'Pan Up'),
            this.kbShifted,
            false,
            () => { this.onToggleKbPan(); },
          )
          this.buildCapsuleBtn(this.useChineseUI ? '收起' : 'Hide', false, false, () => { this.onToggleIme(); })
        }
      }
      .scrollable(ScrollDirection.Horizontal)
      .scrollBar(BarState.Off)
      .width('100%')

      Row({ space: 6 }) {
        TextInput({ placeholder: this.useChineseUI ? '实时输入发送至远端...' : 'Type live to host...', text: this.liveImeBuffer })
          .layoutWeight(1)
          .height(36)
          .backgroundColor('#28FFFFFF')
          .fontColor('#FFFFFF')
          .placeholderColor('#88FFFFFF')
          .borderRadius(10)
          .onChange((val: string) => {
            if (val.length > this.liveImeBuffer.length && val.startsWith(this.liveImeBuffer)) {
              const delta = val.substring(this.liveImeBuffer.length);
              if (delta.length > 0) this.onCommitImeText(delta);
            } else if (val.length < this.liveImeBuffer.length) {
              const delCount = this.liveImeBuffer.length - val.length;
              for (let i = 0; i < delCount; i += 1) this.onSendBackspace();
            } else if (val.length > 0 && val !== this.liveImeBuffer) {
              this.onCommitImeText(val);
            }
            this.liveImeBuffer = val.length > 24 ? val.substring(val.length - 12) : val;
          })
          .onSubmit(() => {
            this.liveImeBuffer = '';
            this.onSendReturn();
          })
        this.buildCapsuleBtn(this.useChineseUI ? '退格' : 'Bksp', false, false, () => { this.onSendBackspace(); })
        this.buildCapsuleBtn(this.useChineseUI ? '回车' : 'Enter', false, false, () => { this.liveImeBuffer = ''; this.onSendReturn(); })
      }.width('100%')
    }
    .width('100%')
    .padding({ left: 10, right: 10, top: 8, bottom: Math.max(10, this.safeBottom + 6) })
    .backgroundColor('#C814161D')
    .backdropBlur(20)
    .border({ width: { top: 0.5 }, color: '#2EFFFFFF' })
  }

  build() {
    Stack({ alignContent: Alignment.TopEnd }) {
      // Top floating pill or scrollable expanded capsule
      Column({ space: 8 }) {
        if (!this.expanded) {
          Row({ space: 6 }) {
            Column().width(7).height(7).borderRadius(4).backgroundColor('#FFE45C')
            Text('Afar').fontSize(12).fontWeight(FontWeight.Medium).fontColor('#F5FFFFFF')
            if (this.batteryPct >= 0) {
              Text(`${this.batteryPct}%`)
                .fontSize(11)
                .fontColor(this.batteryCharging ? '#34C759' : (this.batteryPct <= 20 ? '#FF453A' : '#CCFFFFFF'))
            }
          }
          .height(30)
          .padding({ left: 11, right: 11 })
          .borderRadius(15)
          .backgroundColor('#B0161820')
          .backdropBlur(20)
          .border({ width: 1, color: '#38FFFFFF' })
          .opacity(this.pillDimmed ? 0.62 : 1.0)
          .onClick(() => { this.expandCapsule(); })
          .gesture(
            PanGesture()
              .onActionStart(() => { this.clearTimers(); this.pillDimmed = false; this.dragStartY = this.pillTopVp; })
              .onActionUpdate((ev: GestureEvent) => {
                const maxY = Math.max(60, this.viewportH - this.safeBottom - 64);
                this.pillTopVp = Math.max(this.safeTop + 8, Math.min(maxY, this.dragStartY + ev.offsetY));
              })
              .onActionEnd((ev: GestureEvent) => {
                if (this.pillTopVp <= this.safeTop + 26) this.pillEdge = 'top';
                else if (ev.offsetX < -48) this.pillEdge = 'left';
                else if (ev.offsetX > 48) this.pillEdge = 'right';
                this.armDimTimer();
              }),
          )
        } else {
          Row({ space: 4 }) {
            Scroll() {
              Row({ space: 4 }) {
                this.buildCapsuleBtn(this.useChineseUI ? '软键盘' : 'Keyboard', this.imeVisible, false, () => {
                  this.onToggleIme(); this.collapseCapsule();
                })
                this.buildCapsuleBtn(this.useChineseUI ? '快捷' : 'Keys', this.shortcutBarOpen, false, () => {
                  this.shortcutBarOpen = !this.shortcutBarOpen; this.collapseCapsule();
                })
                this.buildCapsuleBtn(this.useChineseUI ? '声音' : 'Audio', this.audioDown || this.audioUp, false, () => {
                  this.activeOverlay = this.activeOverlay === 'audio' ? 'none' : 'audio';
                  if (this.activeOverlay === 'none') this.armCollapseTimer(); else this.clearTimers();
                })
                this.buildCapsuleBtn(this.useChineseUI ? '画质' : 'Quality', this.activeOverlay === 'quality', false, () => {
                  this.activeOverlay = this.activeOverlay === 'quality' ? 'none' : 'quality';
                  if (this.activeOverlay === 'none') this.armCollapseTimer(); else this.clearTimers();
                })
                this.buildCapsuleBtn(this.touchModeLabel(), this.touchMode !== 'direct_mouse', false, () => {
                  this.onSetTouchMode(this.nextTouchMode()); this.armCollapseTimer();
                })
                this.buildCapsuleBtn(
                  this.orientationMode === 'landscape' ? (this.useChineseUI ? '竖屏' : 'Portrait') : (this.useChineseUI ? '横屏' : 'Landscape'),
                  this.orientationMode === 'landscape',
                  false,
                  () => { this.onToggleOrientation(); this.armCollapseTimer(); },
                )
                this.buildCapsuleBtn(this.useChineseUI ? '小窗' : 'Mini', false, false, () => { this.onExitToMini(); })
              }
            }
            .scrollable(ScrollDirection.Horizontal)
            .scrollBar(BarState.Off)
            .layoutWeight(1)
            this.buildCapsuleBtn(this.useChineseUI ? '断开' : 'Exit', false, true, () => { this.onDisconnect(); })
            Button('—').width(26).height(26).padding(0).fontSize(12).fontColor('#CCFFFFFF').backgroundColor('#14FFFFFF')
              .borderRadius(13).onClick(() => { this.collapseCapsule(); })
          }
          .height(38)
          .width(Math.min(Math.max(280, this.viewportW - 16), 440))
          .padding({ left: 6, right: 6 })
          .borderRadius(19)
          .backgroundColor('#B8161820')
          .backdropBlur(20)
          .border({ width: 1, color: '#38FFFFFF' })
        }

        if (this.expanded && this.activeOverlay === 'audio') {
          this.buildAudioOverlay()
        } else if (this.expanded && this.activeOverlay === 'quality') {
          this.buildQualityOverlay()
        }
      }
      .alignItems(this.pillEdge === 'left' ? HorizontalAlign.Start : (this.pillEdge === 'top' ? HorizontalAlign.Center : HorizontalAlign.End))
      .position(
        this.pillEdge === 'left'
          ? { x: 8, y: this.pillTopVp }
          : (this.pillEdge === 'top'
            ? { x: Math.max(8, (this.viewportW - (this.expanded ? Math.min(Math.max(280, this.viewportW - 16), 440) : 108)) / 2), y: this.pillTopVp }
            : undefined),
      )
      .margin(this.pillEdge === 'right' ? { top: this.pillTopVp, right: 8 } : { top: 0 })

      if (this.shortcutBarOpen && !this.imeVisible) {
        this.buildFloatingShortcutBar()
      }

      if (this.imeVisible) {
        Column() {
          Blank().layoutWeight(1)
          this.buildImeAccessoryBar()
        }
        .width('100%')
        .height('100%')
        .hitTestBehavior(HitTestMode.Transparent)
      }
    }
    .width('100%')
    .height('100%')
    .hitTestBehavior(HitTestMode.Transparent)
  }
}
