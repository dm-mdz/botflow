import {
  Activity,
  Archive,
  ArrowDown,
  ArrowDownLeft,
  ArrowLeft,
  ArrowRight,
  ArrowUp,
  ArrowUpRight,
  AtSign,
  BarChart3,
  Bell,
  Blocks,
  Bot,
  Brain,
  ChartPie,
  Check,
  ChevronDown,
  ChevronLeft,
  ChevronRight,
  CircleAlert,
  CircleHelp,
  Clock,
  Code,
  Columns2,
  Copy,
  CornerDownLeft,
  Cpu,
  Database,
  DollarSign,
  Download,
  Ellipsis,
  EllipsisVertical,
  ExternalLink,
  Eye,
  EyeOff,
  File,
  FileArchive,
  FileCode,
  FileSpreadsheet,
  FileText,
  Film,
  Flame,
  Folder,
  FolderPlus,
  Gauge,
  GitCompareArrows,
  Globe,
  Grid2x2,
  Grid3x3,
  GripHorizontal,
  HardDrive,
  Heart,
  House,
  Image,
  Kanban,
  KeyRound,
  Keyboard,
  Laptop,
  Layers,
  LayoutGrid,
  LayoutList,
  List,
  Lock,
  LogIn,
  LogOut,
  Maximize2,
  Menu,
  MessageSquare,
  Mic,
  Minimize2,
  Minus,
  Monitor,
  Moon,
  Music,
  Network,
  PanelLeft,
  PanelRight,
  Paperclip,
  Pause,
  Pencil,
  Pin,
  Play,
  Plug,
  Plus,
  Power,
  Presentation,
  QrCode,
  Quote,
  RefreshCw,
  Reply,
  RotateCw,
  Scan,
  Search,
  Send,
  Server,
  Settings,
  Share,
  ShieldAlert,
  ShieldCheck,
  Shrink,
  SlidersHorizontal,
  Smartphone,
  Sparkles,
  Square,
  SquareCheck,
  SquareSlash,
  SquareTerminal,
  Sun,
  Tablet,
  Terminal,
  ThumbsUp,
  Trash2,
  TriangleAlert,
  Upload,
  User,
  Users,
  Video,
  Wifi,
  X,
  Zap,
  ZoomIn,
  ZoomOut,
  type IconNode,
} from 'lucide';

export type { IconNode };

export type IconName =
  | 'panel-left'
  | 'panel-right'
  | 'arrow-left'
  | 'arrow-right'
  | 'arrow-up'
  | 'arrow-down'
  | 'arrow-up-right'
  | 'arrow-down-left'
  | 'corner-down-left'
  | 'sun'
  | 'moon'
  | 'home'
  | 'folder'
  | 'folder-plus'
  | 'clock'
  | 'blocks'
  | 'bar-chart'
  | 'pie-chart'
  | 'chart'
  | 'bell'
  | 'search'
  | 'plus'
  | 'pencil'
  | 'edit'
  | 'chevron-down'
  | 'chevron-right'
  | 'chevron-left'
  | 'terminal'
  | 'terminal-bg'
  | 'globe'
  | 'git-diff'
  | 'brain'
  | 'shield'
  | 'lock'
  | 'settings'
  | 'sliders'
  | 'key'
  | 'cpu'
  | 'network'
  | 'wifi'
  | 'database'
  | 'bot'
  | 'users'
  | 'user'
  | 'layers'
  | 'more-horizontal'
  | 'more-vertical'
  | 'power'
  | 'copy'
  | 'pin'
  | 'pause'
  | 'play'
  | 'trash'
  | 'eye'
  | 'eye-off'
  | 'shield-alert'
  | 'sparkles'
  | 'refresh'
  | 'dollar'
  | 'activity'
  | 'check'
  | 'check-square'
  | 'tasks'
  | 'message'
  | 'chat'
  | 'archive'
  | 'share'
  | 'download'
  | 'upload'
  | 'overview'
  | 'maximize'
  | 'minimize'
  | 'compress'
  | 'help'
  | 'logout'
  | 'log-in'
  | 'x'
  | 'close'
  | 'mcp-dots'
  | 'plug'
  | 'file'
  | 'file-archive'
  | 'file-code'
  | 'file-spreadsheet'
  | 'file-text'
  | 'presentation'
  | 'code'
  | 'image'
  | 'film'
  | 'video'
  | 'music'
  | 'alert-circle'
  | 'alert'
  | 'paperclip'
  | 'at-sign'
  | 'slash-square'
  | 'kanban'
  | 'stop'
  | 'hard-drive'
  | 'laptop'
  | 'monitor'
  | 'smartphone'
  | 'tablet'
  | 'server'
  | 'zap'
  | 'bolt'
  | 'leaf'
  | 'flame'
  | 'thumbs-up'
  | 'heart'
  | 'list'
  | 'grid'
  | 'grid-xl'
  | 'grid-lg'
  | 'grid-md'
  | 'grid-sm'
  | 'columns'
  | 'quote'
  | 'win-minimize'
  | 'win-maximize'
  | 'win-restore'
  | 'grip'
  | 'send'
  | 'mic'
  | 'sidebar'
  | 'keyboard'
  | 'menu'
  | 'zoom-in'
  | 'zoom-out'
  | 'rotate-cw'
  | 'scan'
  | 'qr-code'
  | 'gauge'
  | 'external-link'
  | 'reply'
  | 'dao'
  | 'dao-code'
  | 'dao-video'
  | 'dao-novel'
  | 'dao-ops'
  | 'dao-botflow';

const LEAF_ICON_NODE: IconNode = [
  ['path', { d: 'M11 20A7 7 0 0 1 9.8 6.1C15.5 5 17 4.48 19 2c1 2 2 4.18 2 8 0 5.5-4.78 10-10 10Z' }],
  ['path', { d: 'M2 21c0-3 1.85-5.36 5.08-6C9.5 14.52 12 13 13 12' }],
];

// Custom brand glyphs (BotFlow / Dao exclusive marks not in lucide)
const DAO_BRAND_NODE: IconNode = [
  ['path', { d: 'M7.5 7v10M7.5 11.2a2.6 2.6 0 1 0 0 5.2' }],
  ['path', { d: 'M13.5 11.2a2.4 2.4 0 1 0 0 4.8v-4.8M13.5 13.6v2.4' }],
  ['path', { d: 'M18.2 11.2a2.4 2.4 0 1 0 0 4.8a2.4 2.4 0 1 0 0-4.8' }],
];

const DAO_CODE_BRAND_NODE: IconNode = [
  ['path', { d: 'M8.2 2.6v5.2M8.2 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M13.6 4.6v3.2M13.6 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M19 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M5.9 11h12.2a2.4 2.4 0 0 1 2.4 2.4v5.4a2.4 2.4 0 0 1-2.4 2.4H5.9a2.4 2.4 0 0 1-2.4-2.4v-5.4A2.4 2.4 0 0 1 5.9 11Z' }],
  ['path', { d: 'M7.4 14.3l2.6 1.8l-2.6 1.8' }],
  ['path', { d: 'M12 17.9h4.4' }],
];

const DAO_VIDEO_BRAND_NODE: IconNode = [
  ['path', { d: 'M8.2 2.6v5.2M8.2 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M13.6 4.6v3.2M13.6 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M19 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M5.9 11h12.2a2.4 2.4 0 0 1 2.4 2.4v5.4a2.4 2.4 0 0 1-2.4 2.4H5.9a2.4 2.4 0 0 1-2.4-2.4v-5.4A2.4 2.4 0 0 1 5.9 11Z' }],
  ['path', { d: 'M10.4 13.9l4.8 2.2l-4.8 2.2Z' }],
];

const DAO_NOVEL_BRAND_NODE: IconNode = [
  ['path', { d: 'M8.2 2.6v5.2M8.2 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M13.6 4.6v3.2M13.6 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M19 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M12 14.2v6.8' }],
  ['path', { d: 'M3.6 11.4h5.6a2.8 2.8 0 0 1 2.8 2.8v6.8a2 2 0 0 0-2-2H3.6Z' }],
  ['path', { d: 'M20.4 11.4h-5.6a2.8 2.8 0 0 0-2.8 2.8v6.8a2 2 0 0 1 2-2h6.4Z' }],
];

const DAO_OPS_BRAND_NODE: IconNode = [
  ['path', { d: 'M8.2 2.6v5.2M8.2 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M13.6 4.6v3.2M13.6 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M19 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M5.9 11h12.2a2.4 2.4 0 0 1 2.4 2.4v5.4a2.4 2.4 0 0 1-2.4 2.4H5.9a2.4 2.4 0 0 1-2.4-2.4v-5.4A2.4 2.4 0 0 1 5.9 11Z' }],
  ['path', { d: 'M7 18.2l3-2.6l2.3 1.5l4.4-3.4' }],
  ['path', { d: 'M14.5 13.7h2.2v2.2' }],
];

const DAO_BOTFLOW_BRAND_NODE: IconNode = [
  ['path', { d: 'M8.2 2.6v5.2M8.2 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M13.6 4.6v3.2M13.6 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M19 6.2a1.6 1.6 0 1 1-3.2 0a1.6 1.6 0 0 1 3.2 0' }],
  ['path', { d: 'M6.2 14.3C6.2 11.4 8.5 10.0 10.9 10.3C11.9 10.4 12.7 10.9 13.3 11.5C14.7 10.8 16.9 11.3 17.8 13.1C18.2 13.8 18.3 14.5 18.3 15.1C20.2 15.8 20.6 18.4 19.1 19.9C18.1 20.9 16.5 21.1 15.1 20.7C13.9 22.1 10.1 22.1 8.9 20.7C7.5 21.1 5.9 20.9 4.9 19.9C3.4 18.4 3.8 15.5 6.2 14.3Z' }],
  ['path', { d: 'M10.5 16.0v1.6' }],
  ['path', { d: 'M13.5 16.0v1.6' }],
];

/**
 * Authoritative icon registry backed by official `lucide` (ISC) IconNode primitives,
 * plus BotFlow/Dao brand glyphs.
 */
export const ICON_NODES: Record<IconName, IconNode> = {
  'panel-left': PanelLeft,
  'panel-right': PanelRight,
  'arrow-left': ArrowLeft,
  'arrow-right': ArrowRight,
  'arrow-up': ArrowUp,
  'arrow-down': ArrowDown,
  'arrow-up-right': ArrowUpRight,
  'arrow-down-left': ArrowDownLeft,
  'corner-down-left': CornerDownLeft,
  sun: Sun,
  moon: Moon,
  home: House,
  folder: Folder,
  'folder-plus': FolderPlus,
  clock: Clock,
  blocks: Blocks,
  'bar-chart': BarChart3,
  'pie-chart': ChartPie,
  chart: BarChart3,
  bell: Bell,
  search: Search,
  plus: Plus,
  pencil: Pencil,
  edit: Pencil,
  'chevron-down': ChevronDown,
  'chevron-right': ChevronRight,
  'chevron-left': ChevronLeft,
  terminal: Terminal,
  'terminal-bg': SquareTerminal,
  globe: Globe,
  'git-diff': GitCompareArrows,
  brain: Brain,
  shield: ShieldCheck,
  lock: Lock,
  settings: Settings,
  sliders: SlidersHorizontal,
  key: KeyRound,
  cpu: Cpu,
  network: Network,
  wifi: Wifi,
  database: Database,
  bot: Bot,
  users: Users,
  user: User,
  layers: Layers,
  'more-horizontal': Ellipsis,
  'more-vertical': EllipsisVertical,
  power: Power,
  copy: Copy,
  pin: Pin,
  pause: Pause,
  play: Play,
  trash: Trash2,
  eye: Eye,
  'eye-off': EyeOff,
  'shield-alert': ShieldAlert,
  sparkles: Sparkles,
  refresh: RefreshCw,
  dollar: DollarSign,
  activity: Activity,
  check: Check,
  'check-square': SquareCheck,
  tasks: SquareCheck,
  message: MessageSquare,
  chat: MessageSquare,
  archive: Archive,
  share: Share,
  download: Download,
  upload: Upload,
  overview: FileText,
  maximize: Maximize2,
  minimize: Minimize2,
  compress: Shrink,
  help: CircleHelp,
  logout: LogOut,
  'log-in': LogIn,
  x: X,
  close: X,
  'mcp-dots': LayoutGrid,
  plug: Plug,
  file: File,
  'file-archive': FileArchive,
  'file-code': FileCode,
  'file-spreadsheet': FileSpreadsheet,
  'file-text': FileText,
  presentation: Presentation,
  code: Code,
  image: Image,
  film: Film,
  video: Video,
  music: Music,
  'alert-circle': CircleAlert,
  alert: TriangleAlert,
  paperclip: Paperclip,
  'at-sign': AtSign,
  'slash-square': SquareSlash,
  kanban: Kanban,
  stop: Square,
  'hard-drive': HardDrive,
  laptop: Laptop,
  monitor: Monitor,
  smartphone: Smartphone,
  tablet: Tablet,
  server: Server,
  zap: Zap,
  bolt: Zap,
  leaf: LEAF_ICON_NODE,
  flame: Flame,
  'thumbs-up': ThumbsUp,
  heart: Heart,
  list: List,
  grid: LayoutGrid,
  'grid-xl': LayoutGrid,
  'grid-lg': Grid2x2,
  'grid-md': Grid3x3,
  'grid-sm': LayoutList,
  columns: Columns2,
  quote: Quote,
  'win-minimize': Minus,
  'win-maximize': Square,
  'win-restore': Copy,
  grip: GripHorizontal,
  send: Send,
  mic: Mic,
  sidebar: PanelLeft,
  keyboard: Keyboard,
  menu: Menu,
  'zoom-in': ZoomIn,
  'zoom-out': ZoomOut,
  'rotate-cw': RotateCw,
  scan: Scan,
  'qr-code': QrCode,
  gauge: Gauge,
  'external-link': ExternalLink,
  reply: Reply,
  dao: DAO_BRAND_NODE,
  'dao-code': DAO_CODE_BRAND_NODE,
  'dao-video': DAO_VIDEO_BRAND_NODE,
  'dao-novel': DAO_NOVEL_BRAND_NODE,
  'dao-ops': DAO_OPS_BRAND_NODE,
  'dao-botflow': DAO_BOTFLOW_BRAND_NODE,
};

/** Icons that fill solid currentColor when `filled={true}` is requested. */
export const SOLID_FILL_ICONS: ReadonlySet<IconName> = new Set<IconName>(['stop', 'heart']);
