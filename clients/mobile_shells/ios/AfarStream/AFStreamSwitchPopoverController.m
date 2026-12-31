/**
 ******************************************************************************
 * @file    AFStreamSwitchPopoverController.m
 * @author  Afar_C / BotFlow
 * @version 1.0.0
 * @brief   BotFlow DE-01 liquid-glass Display Quality (Resolution / FPS) & Disconnect
 *          popover controller bridged cleanly to `onApplyLayout` (6438) & stop callbacks
 *          with zero AFArrange / AFBridge / AFStore / AFClient coupling.
 ******************************************************************************
 */

#import "AFStreamSwitchPopoverController.h"

#if TARGET_OS_IPHONE

#import "AFStreamGlassUI.h"

typedef struct {
  int width;
  int height;
  const char *zh;
  const char *en;
} AFQualityResPreset;

static const AFQualityResPreset kAFResPresets[] = {
  { 0, 0, "自适应", "Auto" },
  { 1280, 720, "720p", "720p" },
  { 1920, 1080, "1080p", "1080p" },
  { 2560, 1440, "2K", "2K" },
};
static const int kAFFpsPresets[] = { 30, 60, 120 };

@interface AFStreamSwitchPopoverController ()
@property (nonatomic, weak) UIView *hostView;
@property (nonatomic, strong, nullable) UIView *backdropView;
@property (nonatomic, strong, nullable) UIView *cardView;
@property (nonatomic, assign, readwrite) BOOL switchOverlayVisible;
@property (nonatomic, assign, readwrite) BOOL switchingDevice;
@property (nonatomic, assign, readwrite) BOOL arrangeOverlayVisible;
@property (nonatomic, assign, readwrite) BOOL arrangeInFlight;
@property (nonatomic, assign) int selectedWidth;
@property (nonatomic, assign) int selectedHeight;
@property (nonatomic, assign) int selectedFps;
@end

@implementation AFStreamSwitchPopoverController

- (instancetype)initWithHostView:(UIView *)hostView {
  self = [super init];
  if (self != nil) {
    _hostView = hostView;
    _selectedWidth = 0;
    _selectedHeight = 0;
    _selectedFps = 60;
  }
  return self;
}

- (AFStreamSessionConfig *)config {
  return [self.delegate switchPopoverConfig:self];
}

- (BOOL)ownsTouchView:(UIView *)view {
  return (self.backdropView != nil && [view isDescendantOfView:self.backdropView]);
}

- (void)handleSwitchDeviceButtonTapped {
  if ([self.delegate switchPopoverIsHostClosed:self]) { return; }
  if (self.switchOverlayVisible || self.arrangeOverlayVisible) {
    [self dismissAllAnimated:YES];
    return;
  }
  AFStreamSessionConfig *cfg = self.config;
  if (self.selectedWidth == 0 && self.selectedHeight == 0 && cfg.width > 0 && cfg.height > 0) {
    for (size_t i = 1; i < sizeof(kAFResPresets) / sizeof(kAFResPresets[0]); ++i) {
      if (kAFResPresets[i].width == (int)cfg.width && kAFResPresets[i].height == (int)cfg.height) {
        self.selectedWidth = kAFResPresets[i].width;
        self.selectedHeight = kAFResPresets[i].height;
        break;
      }
    }
  }
  if (cfg.fps == 30 || cfg.fps == 60 || cfg.fps == 120) {
    self.selectedFps = (int)cfg.fps;
  }
  [self presentQualityPopover];
}

- (void)presentArrangeOverlayFromSwitchHandoff:(BOOL)fromSwitch {
  (void)fromSwitch;
  [self handleSwitchDeviceButtonTapped];
}

- (void)presentQualityPopover {
  UIView *host = self.hostView;
  if (host == nil) { return; }
  [self.delegate switchPopoverWillPresentOverlay:self fromHandoff:NO];
  self.switchOverlayVisible = YES;
  self.arrangeOverlayVisible = YES;

  BOOL zh = self.config.useChineseUI;
  UIView *backdrop = [[UIView alloc] init];
  backdrop.translatesAutoresizingMaskIntoConstraints = NO;
  backdrop.backgroundColor = AFGlassBackdropColor();
  backdrop.alpha = 0.0;
  UITapGestureRecognizer *bgTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(handleBackdropTap:)];
  bgTap.cancelsTouchesInView = NO;
  [backdrop addGestureRecognizer:bgTap];
  [host addSubview:backdrop];
  AFGlassPinEdges(backdrop, host, 0.0, 0.0);
  self.backdropView = backdrop;

  UIView *card = AFGlassMakeModalCard(18.0, 0.18, 0.22, 3.0);
  card.accessibilityIdentifier = @"afar_stream_quality_popover";
  [backdrop addSubview:card];
  self.cardView = card;

  UILabel *titleLbl = AFGlassMakeLabel(zh ? @"画质与连接" : @"Quality & Connection",
                                       15.0, UIFontWeightSemibold, [UIColor whiteColor]);
  UIButton *closeBtn = AFGlassMakeCloseButton(zh, self, @selector(handleCloseTap));
  UIStackView *hdr = AFGlassMakeStack(@[ titleLbl, closeBtn ], UILayoutConstraintAxisHorizontal, 8.0);
  hdr.distribution = UIStackViewDistributionEqualSpacing;

  UILabel *resLbl = AFGlassMakeLabel(zh ? @"分辨率" : @"Resolution",
                                     11.5, UIFontWeightMedium, AFGlassWhite(0.68));

  UIStackView *resRow = [[UIStackView alloc] init];
  resRow.axis = UILayoutConstraintAxisHorizontal;
  resRow.spacing = 6.0;
  resRow.distribution = UIStackViewDistributionFillEqually;
  for (NSInteger i = 0; i < (NSInteger)(sizeof(kAFResPresets) / sizeof(kAFResPresets[0])); ++i) {
    BOOL active = (self.selectedWidth == kAFResPresets[i].width && self.selectedHeight == kAFResPresets[i].height);
    NSString *label = [NSString stringWithUTF8String:(zh ? kAFResPresets[i].zh : kAFResPresets[i].en)];
    UIButton *btn = [self makeChipButtonWithTitle:label active:active tag:(100 + i) action:@selector(handleResChipTap:)];
    [resRow addArrangedSubview:btn];
  }

  UILabel *fpsLbl = AFGlassMakeLabel(zh ? @"帧率" : @"Frame Rate",
                                     11.5, UIFontWeightMedium, AFGlassWhite(0.68));

  UIStackView *fpsRow = [[UIStackView alloc] init];
  fpsRow.axis = UILayoutConstraintAxisHorizontal;
  fpsRow.spacing = 6.0;
  fpsRow.distribution = UIStackViewDistributionFillEqually;
  for (NSInteger i = 0; i < (NSInteger)(sizeof(kAFFpsPresets) / sizeof(kAFFpsPresets[0])); ++i) {
    BOOL active = (self.selectedFps == kAFFpsPresets[i]);
    NSString *label = [NSString stringWithFormat:@"%d fps", kAFFpsPresets[i]];
    UIButton *btn = [self makeChipButtonWithTitle:label active:active tag:(200 + i) action:@selector(handleFpsChipTap:)];
    [fpsRow addArrangedSubview:btn];
  }

  UIView *sep = [[UIView alloc] init];
  sep.translatesAutoresizingMaskIntoConstraints = NO;
  sep.backgroundColor = AFGlassWhite(0.12);
  [sep.heightAnchor constraintEqualToConstant:0.75].active = YES;

  UIButton *disconnectBtn = [UIButton buttonWithType:UIButtonTypeCustom];
  disconnectBtn.translatesAutoresizingMaskIntoConstraints = NO;
  disconnectBtn.accessibilityIdentifier = @"afar_popover_disconnect";
  disconnectBtn.pointerInteractionEnabled = YES;
  disconnectBtn.backgroundColor = [UIColor colorWithRed:1.0 green:69.0 / 255.0 blue:58.0 / 255.0 alpha:0.14];
  disconnectBtn.layer.cornerRadius = 11.0;
  disconnectBtn.layer.borderWidth = 1.0;
  disconnectBtn.layer.borderColor = [UIColor colorWithRed:1.0 green:69.0 / 255.0 blue:58.0 / 255.0 alpha:0.32].CGColor;
  [disconnectBtn addTarget:self action:@selector(handleDisconnectTap) forControlEvents:UIControlEventTouchUpInside];
  UIImageView *dIco = [[UIImageView alloc]
      initWithImage:AFGlassSymbolImage(@"power", 13.5, UIImageSymbolWeightSemibold)];
  dIco.translatesAutoresizingMaskIntoConstraints = NO;
  dIco.userInteractionEnabled = NO;
  dIco.tintColor = AFGlassRed(1.0);
  UILabel *dLbl = AFGlassMakeLabel(zh ? @"断开当前连接" : @"Disconnect Current Session",
                                   13.0, UIFontWeightSemibold, AFGlassRed(1.0));
  UIStackView *dInner = AFGlassMakeStack(@[ dIco, dLbl ], UILayoutConstraintAxisHorizontal, 7.0);
  dInner.userInteractionEnabled = NO;
  [disconnectBtn addSubview:dInner];
  [NSLayoutConstraint activateConstraints:@[
    [disconnectBtn.heightAnchor constraintEqualToConstant:40.0],
    [dInner.centerXAnchor constraintEqualToAnchor:disconnectBtn.centerXAnchor],
    [dInner.centerYAnchor constraintEqualToAnchor:disconnectBtn.centerYAnchor],
  ]];

  UIStackView *col = [[UIStackView alloc] initWithArrangedSubviews:@[ hdr, resLbl, resRow, fpsLbl, fpsRow, sep, disconnectBtn ]];
  col.translatesAutoresizingMaskIntoConstraints = NO;
  col.axis = UILayoutConstraintAxisVertical;
  col.spacing = 10.0;
  [card addSubview:col];
  AFGlassPinEdges(col, card, 14.0, 14.0);

  NSLayoutConstraint *prefW = [card.widthAnchor constraintEqualToConstant:304.0];
  prefW.priority = UILayoutPriorityDefaultHigh;
  [NSLayoutConstraint activateConstraints:@[
    [card.centerXAnchor constraintEqualToAnchor:backdrop.centerXAnchor],
    [card.centerYAnchor constraintEqualToAnchor:backdrop.centerYAnchor],
    prefW,
    [card.widthAnchor constraintLessThanOrEqualToAnchor:backdrop.safeAreaLayoutGuide.widthAnchor constant:-28.0],
  ]];

  [self.delegate switchPopoverBringBannerToFront:self];
  [UIView animateWithDuration:0.18 animations:^{ backdrop.alpha = 1.0; }];
}

- (UIButton *)makeChipButtonWithTitle:(NSString *)title active:(BOOL)active tag:(NSInteger)tag action:(SEL)action {
  UIButton *btn = [UIButton buttonWithType:UIButtonTypeCustom];
  btn.tag = tag;
  btn.translatesAutoresizingMaskIntoConstraints = NO;
  btn.pointerInteractionEnabled = YES;
  btn.layer.cornerRadius = 11.0;
  btn.layer.borderWidth = 1.0;
  btn.backgroundColor = active ? AFGlassYellow(0.18) : AFGlassWhite(0.08);
  btn.layer.borderColor = (active ? AFGlassYellow(0.42) : AFGlassWhite(0.14)).CGColor;
  UILabel *lbl = AFGlassMakeLabel(title, 12.0, active ? UIFontWeightSemibold : UIFontWeightMedium,
                                  active ? AFGlassYellow(1.0) : AFGlassWhite(0.92));
  lbl.textAlignment = NSTextAlignmentCenter;
  [btn addSubview:lbl];
  AFGlassPinEdges(lbl, btn, 7.0, 6.0);
  [btn.heightAnchor constraintEqualToConstant:32.0].active = YES;
  [btn addTarget:self action:action forControlEvents:UIControlEventTouchUpInside];
  return btn;
}

- (void)handleCloseTap {
  [self dismissAllAnimated:YES];
}

- (void)handleBackdropTap:(UITapGestureRecognizer *)tap {
  if (self.cardView != nil && CGRectContainsPoint(self.cardView.bounds, [tap locationInView:self.cardView])) {
    return;
  }
  [self dismissAllAnimated:YES];
}

- (void)handleResChipTap:(UIButton *)sender {
  NSInteger idx = sender.tag - 100;
  if (idx < 0 || idx >= (NSInteger)(sizeof(kAFResPresets) / sizeof(kAFResPresets[0]))) { return; }
  self.selectedWidth = kAFResPresets[idx].width;
  self.selectedHeight = kAFResPresets[idx].height;
  [self emitDisplaySettingsAndDismiss];
}

- (void)handleFpsChipTap:(UIButton *)sender {
  NSInteger idx = sender.tag - 200;
  if (idx < 0 || idx >= (NSInteger)(sizeof(kAFFpsPresets) / sizeof(kAFFpsPresets[0]))) { return; }
  self.selectedFps = kAFFpsPresets[idx];
  [self emitDisplaySettingsAndDismiss];
}

- (void)emitDisplaySettingsAndDismiss {
  void (^applyCb)(NSDictionary<NSString *, id> *, AFStreamDisplayResultBlock) =
      [self.delegate switchPopoverApplyLayoutHandler:self];
  NSDictionary<NSString *, id> *payload = @{
    @"maxWidth": @(self.selectedWidth),
    @"maxHeight": @(self.selectedHeight),
    @"fps": @(self.selectedFps),
  };
  if (applyCb != nil) {
    applyCb(payload, ^(NSDictionary<NSString *, id> *data, NSString *errCode, NSString *errMsg) {
      (void)data; (void)errCode; (void)errMsg;
    });
  }
  BOOL zh = self.config.useChineseUI;
  NSString *resName = (self.selectedWidth > 0) ? [NSString stringWithFormat:@"%dx%d", self.selectedWidth, self.selectedHeight]
                                               : (zh ? @"自适应" : @"Auto");
  NSString *hint = zh ? [NSString stringWithFormat:@"已切换画质：%@ · %d fps", resName, self.selectedFps]
                      : [NSString stringWithFormat:@"Display updated: %@ · %d fps", resName, self.selectedFps];
  [self.delegate switchPopover:self showBanner:hint autoHideSec:1.8];
  [self dismissAllAnimated:YES];
}

- (void)handleDisconnectTap {
  [self dismissAllAnimated:NO];
  [self.delegate switchPopoverRequestDisconnectSession:self];
}

- (void)dismissSwitchOverlayAnimated:(BOOL)animated { [self dismissAllAnimated:animated]; }
- (void)dismissArrangeOverlayAnimated:(BOOL)animated { [self dismissAllAnimated:animated]; }

- (void)dismissAllAnimated:(BOOL)animated {
  UIView *backdrop = self.backdropView;
  if (backdrop == nil) {
    self.switchOverlayVisible = NO;
    self.arrangeOverlayVisible = NO;
    return;
  }
  self.backdropView = nil;
  self.cardView = nil;
  self.switchOverlayVisible = NO;
  self.arrangeOverlayVisible = NO;
  if (animated) {
    [UIView animateWithDuration:0.16 animations:^{ backdrop.alpha = 0.0; } completion:^(BOOL finished) {
      (void)finished;
      [backdrop removeFromSuperview];
    }];
  } else {
    [backdrop removeFromSuperview];
  }
  [self.delegate switchPopoverDidDismissOverlay:self animated:animated];
}

@end

#endif /* TARGET_OS_IPHONE */
