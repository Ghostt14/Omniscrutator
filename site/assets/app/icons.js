// Symbols and app icons, drawn on a 16 point grid. The `sb.` set is the launcher's own, from
// assets/icons. The rest stand in for the system symbols a browser has no font for.
// Parts are split by "|". A part that starts with "#" is filled, and the others are stroked.
const dot = (x, y, r = .85) => `#M${x - r} ${y}a${r} ${r} 0 1 0 ${2 * r} 0a${r} ${r} 0 1 0 ${-2 * r} 0Z`
const ring = (x, y, r) => `M${x - r} ${y}a${r} ${r} 0 1 0 ${2 * r} 0a${r} ${r} 0 1 0 ${-2 * r} 0Z`
const box = (x, y, w, h, r) => `M${x + r} ${y}h${w - 2 * r}a${r} ${r} 0 0 1 ${r} ${r}v${h - 2 * r}a${r} ${r} 0 0 1 ${-r} ${r}h${2 * r - w}a${r} ${r} 0 0 1 ${-r} ${-r}v${2 * r - h}a${r} ${r} 0 0 1 ${r} ${-r}Z`

const own = {
  audio: 'M3.25 6H4.75L7.5 3.25V12.75L4.75 10H3.25A1.25 1.25 0 0 1 2 8.75V7.25A1.25 1.25 0 0 1 3.25 6ZM10.195 6.055A2.75 2.75 0 0 1 10.195 9.945M12.139 4.111A5.5 5.5 0 0 1 12.139 11.889',
  calculator: 'M2.875 3.875H6.875M4.875 1.875V5.875M9.875 3.875H13.875M3.375 9.375L6.375 12.375M6.375 9.375L3.375 12.375M9.875 9.75H13.875M9.875 12H13.875',
  camera: `M3.75 3.5H5L6.5 2H9.5L11 3.5H12.25A2 2 0 0 1 14.25 5.5V11A2 2 0 0 1 12.25 13H3.75A2 2 0 0 1 1.75 11V5.5A2 2 0 0 1 3.75 3.5Z|${ring(8, 8.25, 2.25)}`,
  chat: 'M4.85 3.163H11.025A2.85 2.85 0 0 1 13.875 6.013V9.338A2.85 2.85 0 0 1 11.025 12.188V14.563L8.65 12.188H4.85A2.85 2.85 0 0 1 2 9.338V6.013A2.85 2.85 0 0 1 4.85 3.163ZM4.85 6.488H11.025M4.85 8.863H8.65',
  clipboard: 'M5.5 2.875H5A2 2 0 0 0 3 4.875V12.375A2 2 0 0 0 5 14.375H11A2 2 0 0 0 13 12.375V4.875A2 2 0 0 0 11 2.875H10.5M6.5 1.625H9.5A1 1 0 0 1 10.5 2.625V3.125A1 1 0 0 1 9.5 4.125H6.5A1 1 0 0 1 5.5 3.125V2.625A1 1 0 0 1 6.5 1.625ZM6 7.875H10M6 10.625H8.5',
  'color-picker': 'M7.78 6.566L3.643 10.702V12.357H5.298L9.434 8.22M6.401 5.187L10.813 9.599M7.228 6.014L9.526 3.716A1.95 1.95 0 0 1 12.284 6.474L9.986 8.772M2.724 13.276L3.643 12.357',
  'dark-mode': `M7.438 2.3V13.7M7.438 5.625H12.619M7.438 8H13.138M7.438 10.375H12.619|${ring(7.438, 8, 5.7)}`,
  dictionary: 'M1.955 3.725H5.443A2.558 2.558 0 0 1 8 6.283V13.723A1.86 1.86 0 0 0 6.14 11.863H1.955ZM14.045 3.725H10.558A2.558 2.558 0 0 0 8 6.283V13.723A1.86 1.86 0 0 1 9.86 11.863H14.045ZM4.047 6.515H5.675M4.047 8.84H5.675M10.325 6.515H11.953M10.325 8.84H11.953',
  'dock-bar': 'M3.815 3.1H12.185A1.86 1.86 0 0 1 14.045 4.96V10.54A1.86 1.86 0 0 1 12.185 12.4H3.815A1.86 1.86 0 0 1 1.955 10.54V4.96A1.86 1.86 0 0 1 3.815 3.1ZM5.675 9.843H10.325',
  download: 'M8 1.237V7.762M4.4 4.163L8 7.762L11.6 4.163M2.6 10.013V10.463A1.35 1.35 0 0 0 3.95 11.813H12.05A1.35 1.35 0 0 0 13.4 10.463V10.013',
  emoji: `M5.25 9.25A3.25 3.25 0 0 0 10.75 9.25|${ring(8, 7.75, 6.125)}|${dot(5.75, 6.25, 0.875)}|${dot(10.25, 6.25, 0.875)}`,
  files: `M6.832 12.375H3.5A1.5 1.5 0 0 1 2 10.875V3.875A1.5 1.5 0 0 1 3.5 2.375H6L7.5 3.875H12.5A1.5 1.5 0 0 1 14 5.375V6.38M12.841 11.966L14.5 13.625|${ring(11.25, 10.375, 2.25)}`,
  keyboard: `M3.63 3.337H12.37A1.84 1.84 0 0 1 14.21 5.178V10.698A1.84 1.84 0 0 1 12.37 12.538H3.63A1.84 1.84 0 0 1 1.79 10.698V5.178A1.84 1.84 0 0 1 3.63 3.337ZM5.7 10.238H10.3|${dot(4.55, 5.868, 0.736)}|${dot(6.85, 5.868, 0.736)}|${dot(9.15, 5.868, 0.736)}|${dot(11.45, 5.868, 0.736)}|${dot(5.7, 8.053, 0.736)}|${dot(8, 8.053, 0.736)}|${dot(10.3, 8.053, 0.736)}`,
  lock: `M5 6.125H11A2 2 0 0 1 13 8.125V11.375A2 2 0 0 1 11 13.375H5A2 2 0 0 1 3 11.375V8.125A2 2 0 0 1 5 6.125ZM5.25 6.125V4.125A2.75 2.75 0 0 1 10.75 4.125V6.125|${dot(8, 9.75, 0.9)}`,
  'media-next': 'M4 3.75L10.25 8L4 12.25ZM12.75 3.75V12.25',
  'media-play-pause': 'M2.375 3.75L8.625 8L2.375 12.25ZM11.125 3.75V12.25M13.875 3.75V12.25',
  'media-prev': 'M12 3.75L5.75 8L12 12.25ZM3.25 3.75V12.25',
  mute: 'M3.875 6H5.375L8.125 3.25V12.75L5.375 10H3.875A1.25 1.25 0 0 1 2.625 8.75V7.25A1.25 1.25 0 0 1 3.875 6ZM10.625 6.25L14.125 9.75M14.125 6.25L10.625 9.75',
  opencode: 'M4.75 3H11.75A2.5 2.5 0 0 1 14.25 5.5V9.5A2.5 2.5 0 0 1 11.75 12H7.75L5.25 14.5V12H4.75A2.5 2.5 0 0 1 2.25 9.5V5.5A2.5 2.5 0 0 1 4.75 3ZM5.5 5.5L7.5 7.5L5.5 9.5M9 9.5H11',
  'paste-deck': 'M4.16 6.238H11.84A1.92 1.92 0 0 1 13.76 8.158V11.518A1.92 1.92 0 0 1 11.84 13.438H4.16A1.92 1.92 0 0 1 2.24 11.518V8.158A1.92 1.92 0 0 1 4.16 6.238ZM3.92 3.838H12.08M5.6 1.438H10.4M5.36 9.838H10.64',
  processes: 'M5.625 4.2H10.375A1.425 1.425 0 0 1 11.8 5.625V10.375A1.425 1.425 0 0 1 10.375 11.8H5.625A1.425 1.425 0 0 1 4.2 10.375V5.625A1.425 1.425 0 0 1 5.625 4.2ZM7.288 6.575H8.713A0.712 0.712 0 0 1 9.425 7.288V8.713A0.712 0.712 0 0 1 8.713 9.425H7.288A0.712 0.712 0 0 1 6.575 8.713V7.288A0.712 0.712 0 0 1 7.288 6.575ZM6.575 2.063V4.2M6.575 11.8V13.938M2.063 6.575H4.2M11.8 6.575H13.938M9.425 2.063V4.2M9.425 11.8V13.938M2.063 9.425H4.2M11.8 9.425H13.938',
  quicklinks: 'M6.842 8.568A3 3 0 0 0 11.359 8.884L13.303 6.939A3 3 0 0 0 9.061 2.697L8 3.757M9.158 7.432A3 3 0 0 0 4.641 7.116L2.697 9.061A3 3 0 0 0 6.939 13.303L8 12.243',
  quit: 'M10.894 4.361A4.7 4.7 0 1 1 5.106 4.361M8 1.485V6.89',
  refresh: 'M13.133 10.844A5.25 5.25 0 1 1 12.087 4.913M12.087 1.913V4.913H9.087',
  schedule: `M4.5 3.25H11.5A2 2 0 0 1 13.5 5.25V12A2 2 0 0 1 11.5 14H4.5A2 2 0 0 1 2.5 12V5.25A2 2 0 0 1 4.5 3.25ZM2.5 6.75H13.5M5.5 1.75V4.25M10.5 1.75V4.25|${dot(5.5, 10.375, 0.85)}|${dot(8, 10.375, 0.85)}|${dot(10.5, 10.375, 0.85)}`,
  'screen-ocr': 'M1.875 5.313V3.813A2 2 0 0 1 3.875 1.813H5.375M10.875 1.813H12.375A2 2 0 0 1 14.375 3.813V5.313M14.375 10.813V12.313A2 2 0 0 1 12.375 14.313H10.875M5.375 14.313H3.875A2 2 0 0 1 1.875 12.313V10.813M5.125 6.813H11.125M5.125 9.313H9.125',
  scripts: 'M4.813 1.438H9.563L13.313 5.188V11.938A2 2 0 0 1 11.313 13.938H4.813A2 2 0 0 1 2.813 11.938V3.438A2 2 0 0 1 4.813 1.438ZM9.563 1.438V4.188A1 1 0 0 0 10.563 5.188H13.313M5.313 7.938L7.063 9.688L5.313 11.438M8.563 11.438H10.813',
  secrets: `M7.593 8.157L13.183 2.567L14.498 3.883M11.538 4.212L12.854 5.527|${ring(5.62, 10.13, 2.79)}`,
  settings: `M2 5H8.5M12.5 5H14M2 11H3.5M7.5 11H14|${ring(10.5, 5, 2)}|${ring(5.5, 11, 2)}`,
  sleep: 'M8.445 1.813A5.75 5.75 0 1 0 14.187 7.555A4.5 4.5 0 0 1 8.445 1.813Z',
  snippets: `M5.195 2.645H5.195A1.53 1.53 0 0 0 3.665 4.175V6.47A1.53 1.53 0 0 1 2.135 8A1.53 1.53 0 0 1 3.665 9.53V11.825A1.53 1.53 0 0 0 5.195 13.355M10.805 2.645A1.53 1.53 0 0 1 12.335 4.175V6.47A1.53 1.53 0 0 0 13.865 8A1.53 1.53 0 0 0 12.335 9.53V11.825A1.53 1.53 0 0 1 10.805 13.355|${dot(6.215, 8, 0.765)}|${dot(8, 8, 0.765)}|${dot(9.785, 8, 0.765)}`,
  tabs: 'M3.628 3.525H11.872A1.94 1.94 0 0 1 13.813 5.465V11.285A1.94 1.94 0 0 1 11.872 13.225H3.628A1.94 1.94 0 0 1 1.688 11.285V5.465A1.94 1.94 0 0 1 3.628 3.525ZM6.78 3.525V5.95A0.97 0.97 0 0 0 7.75 6.92H13.813',
  timers: `M6.375 1.625H9.375M7.875 1.625V3.625M7.875 8.875L9.875 6.875|${ring(7.875, 8.875, 5.25)}`,
  uninstall: 'M2.25 4.25H13.75M6 4.25V3A1.25 1.25 0 0 1 7.25 1.75H8.75A1.25 1.25 0 0 1 10 3V4.25M3.75 4.25V12.75A1.5 1.5 0 0 0 5.25 14.25H10.75A1.5 1.5 0 0 0 12.25 12.75V4.25M6.75 7V11.5M9.25 7V11.5',
  weather: 'M6.605 12.685A1.88 1.88 0 1 1 7.091 8.989A2.82 2.82 0 1 1 12.624 9.401A1.645 1.645 0 0 1 12.48 12.685ZM4.54 6.837A1.997 1.997 0 0 1 7.245 3.974M2.845 5.635H1.788M3.809 3.309L3.061 2.561M6.135 2.345V1.288',
  widgets: 'M3.473 2.125H5.118A1.41 1.41 0 0 1 6.528 3.535V12.465A1.41 1.41 0 0 1 5.118 13.875H3.473A1.41 1.41 0 0 1 2.063 12.465V3.535A1.41 1.41 0 0 1 3.473 2.125ZM10.758 2.125H12.403A1.41 1.41 0 0 1 13.813 3.535V5.18A1.41 1.41 0 0 1 12.403 6.59H10.758A1.41 1.41 0 0 1 9.348 5.18V3.535A1.41 1.41 0 0 1 10.758 2.125ZM10.758 9.41H12.403A1.41 1.41 0 0 1 13.813 10.82V12.465A1.41 1.41 0 0 1 12.403 13.875H10.758A1.41 1.41 0 0 1 9.348 12.465V10.82A1.41 1.41 0 0 1 10.758 9.41Z',
  windows: 'M1.938 8.713V3.963A1.9 1.9 0 0 1 3.838 2.063H8.588M7.163 5.388H11.913A1.9 1.9 0 0 1 13.813 7.288V12.038A1.9 1.9 0 0 1 11.913 13.938H7.163A1.9 1.9 0 0 1 5.263 12.038V7.288A1.9 1.9 0 0 1 7.163 5.388ZM5.263 8.238H13.813',
}

const cloud = 'M4.6 12.6A2.7 2.7 0 0 1 4.3 7.2A3.9 3.9 0 0 1 11.7 6.6A3 3 0 0 1 11.9 12.6Z'
const screen = box(1.8, 3, 12.4, 10, 2)
const part = (x, y, w, h) => `${screen}|#${box(x, y, w, h, .8)}`
const speaker = 'M2.6 6.2H4.6L7.6 3.4V12.6L4.6 9.8H2.6Z'
const arrowRight = 'M2.6 8H13.2M9.4 4.2L13.2 8L9.4 11.8'

const symbols = {
  'chevron.left': 'M10 3.2L5.4 8L10 12.8',
  'chevron.right': 'M6 3.2L10.6 8L6 12.8',
  'chevron.left.forwardslash.chevron.right': 'M4.8 5L1.8 8L4.8 11M11.2 5L14.2 8L11.2 11M9.2 4L6.8 12',
  'arrow.up.forward.app': `${box(2.4, 2.4, 11.2, 11.2, 3)}|M6.2 9.8L9.8 6.2M6.8 6.2H9.8V9.2`,
  'arrow.up.right': 'M4.2 11.8L11.8 4.2M5.6 4.2H11.8V10.4',
  'arrow.right': arrowRight,
  'arrow.clockwise': 'M13 8.4A5 5 0 1 1 10.9 4.2M8.3 1.6L11 4.2L8.4 6.9',
  'arrow.counterclockwise': 'M3 8.4A5 5 0 1 0 5.1 4.2M7.7 1.6L5 4.2L7.6 6.9',
  'arrow.uturn.backward': 'M5.4 3.6L2.4 6.6L5.4 9.6M2.6 6.6H10A3.2 3.2 0 0 1 10 13H7',
  'arrow.left.arrow.right': 'M2.6 5.4H13M10.2 2.8L13 5.4L10.2 8M13.4 10.8H3M5.8 8.2L3 10.8L5.8 13.4',
  'arrow.left.and.right': 'M1.8 8H14.2M4.6 5.2L1.8 8L4.6 10.8M11.4 5.2L14.2 8L11.4 10.8',
  'arrow.up.and.down': 'M8 1.8V14.2M5.2 4.6L8 1.8L10.8 4.6M5.2 11.4L8 14.2L10.8 11.4',
  'arrow.up.left.and.arrow.down.right': 'M7 7L3 3M3 6.4V3H6.4M9 9L13 13M13 9.6V13H9.6',
  'arrow.right.to.line': 'M2.2 8H10.4M7.4 5L10.4 8L7.4 11M13.6 3.6V12.4',
  'arrow.triangle.branch': `M4.4 5.2V10.8M4.4 9.4C4.4 7.4 11.6 8.8 11.6 5.6|${ring(4.4, 3.6, 1.5)}|${ring(4.4, 12.4, 1.5)}|${ring(11.6, 4, 1.5)}`,
  'arrow.triangle.2.circlepath': 'M13 6.4A5.2 5.2 0 0 0 3.4 5.4M3.2 2.8V5.6H6M3 9.6A5.2 5.2 0 0 0 12.6 10.6M12.8 13.2V10.4H10',
  'eye': `M1.6 8C3 5.4 5.3 4 8 4S13 5.4 14.4 8C13 10.6 10.7 12 8 12S3 10.6 1.6 8Z|${ring(8, 8, 2)}`,
  'eye.slash': `M1.6 8C3 5.4 5.3 4 8 4S13 5.4 14.4 8C13 10.6 10.7 12 8 12S3 10.6 1.6 8Z|${ring(8, 8, 2)}|M3.2 2.8L12.8 13.2`,
  'xmark': 'M4 4L12 12M12 4L4 12',
  'xmark.circle': `${ring(8, 8, 5.8)}|M6 6L10 10M10 6L6 10`,
  'plus': 'M8 3V13M3 8H13',
  'plus.circle': `${ring(8, 8, 5.8)}|M8 5.4V10.6M5.4 8H10.6`,
  'checkmark': 'M3.2 8.6L6.4 11.8L12.8 4.4',
  'checkmark.circle': `${ring(8, 8, 5.8)}|M5.4 8.3L7.2 10.1L10.6 6`,
  'checkmark.circle.fill': `#${ring(8, 8, 6.2)}M5.1 7.6L4.2 8.5L7.3 11.4L11.9 6L10.9 5.2L7.2 9.6Z`,
  'bolt.fill': '#M9.4 1.4L3.4 9H7.4L6.6 14.6L12.6 7H8.6Z',
  'bolt.slash.fill': '#M9.4 1.4L3.4 9H7.4L6.6 14.6L12.6 7H8.6Z|M2.8 2.8L13.2 13.2',
  'doc.on.clipboard': own.clipboard,
  'doc.on.doc': `${box(2.4, 2, 7.6, 9.4, 1.8)}|M12.2 5.2A1.6 1.6 0 0 1 13.6 6.8V12.4A1.8 1.8 0 0 1 11.8 14.2H7.4A1.6 1.6 0 0 1 5.9 13.6`,
  'doc.text': 'M4.4 1.8H9.2L12.8 5.4V12.6A1.6 1.6 0 0 1 11.2 14.2H4.8A1.6 1.6 0 0 1 3.2 12.6V3.4A1.6 1.6 0 0 1 4.8 1.8M5.8 8H10.2M5.8 10.8H10.2',
  'text.quote': 'M3 4H13M6.4 8H13M6.4 12H13M3 7.4V12.6',
  'list.bullet': `M6 4H13.4M6 8H13.4M6 12H13.4|${dot(3, 4, .9)}|${dot(3, 8, .9)}|${dot(3, 12, .9)}`,
  'text.line.first.and.arrowtriangle.forward': '#M2 2.6L5.4 4.6L2 6.6Z|M8 4.6H14M2.4 9H14M2.4 12.6H14',
  'scissors': `${ring(4.2, 4.4, 1.9)}|${ring(4.2, 11.6, 1.9)}|M5.8 5.6L13.6 11.6M5.8 10.4L13.6 4.4`,
  'textformat': 'M1.8 12.4L5.2 3.8L8.6 12.4M3 9.6H7.4M14 7.4V12.4M14 10A2.3 2.4 0 1 1 9.5 10A2.3 2.4 0 0 1 14 10',
  'character.cursor.ibeam': 'M9.4 2.4H13.4M9.4 13.6H13.4M11.4 2.4V13.6M2 11L4.6 4.6L7.2 11M2.9 9H6.3',
  'folder': 'M2 4.6A1.6 1.6 0 0 1 3.6 3H6.2L7.8 4.8H12.4A1.6 1.6 0 0 1 14 6.4V11.4A1.6 1.6 0 0 1 12.4 13H3.6A1.6 1.6 0 0 1 2 11.4Z',
  'folder.fill': '#M2 4.6A1.6 1.6 0 0 1 3.6 3H6.2L7.8 4.8H12.4A1.6 1.6 0 0 1 14 6.4V11.4A1.6 1.6 0 0 1 12.4 13H3.6A1.6 1.6 0 0 1 2 11.4Z',
  'dollarsign.circle': `${ring(8, 8, 5.8)}|M8 4.4V11.6M9.6 6.2C9.6 5.4 8.9 5 8 5S6.3 5.4 6.3 6.3C6.3 7.2 7.1 7.6 8 7.9S9.7 8.6 9.7 9.6C9.7 10.5 8.9 11 8 11S6.3 10.5 6.3 9.7`,
  'ellipsis': `${dot(4, 8, 1.1)}|${dot(8, 8, 1.1)}|${dot(12, 8, 1.1)}`,
  'quote.bubble': `${own.chat.split('M4.85 6.488')[0]}|M6.4 6.2V8.2L5.6 9.2M9.6 6.2V8.2L8.8 9.2`,
  'hand.raised': 'M5.6 8.2V3.8A.9 .9 0 0 1 7.4 3.8V7.4M7.4 7.4V2.8A.9 .9 0 0 1 9.2 2.8V7.4M9.2 7.4V3.6A.9 .9 0 0 1 11 3.6V7.8M11 7.8V5.2A.9 .9 0 0 1 12.8 5.2V10A3.8 3.8 0 0 1 9 13.8H7.8A3.8 3.8 0 0 1 4.6 12L2.8 9.2A.95 .95 0 0 1 4.3 8.1L5.6 9.4',
  'magnifyingglass': `${ring(6.8, 6.8, 4.4)}|M10.2 10.2L13.8 13.8`,
  'house': 'M2 7.8L8 2.6L14 7.8M3.8 6.6V13.2H12.2V6.6M6.6 13V9.4H9.4V13',
  'internaldrive': `M3.7 4.4A1.4 1.4 0 0 1 5 3.6H11A1.4 1.4 0 0 1 12.3 4.4L14 8.6V11A1.4 1.4 0 0 1 12.6 12.4H3.4A1.4 1.4 0 0 1 2 11V8.6ZM2.2 8.6H13.8M4.4 10.5H8|${dot(11.4, 10.5, .8)}`,
  'location.fill': '#M14 2L2 7.2L7.6 8.4L8.8 14Z',
  'thermometer.medium': `M6.4 9.2V3.6A1.6 1.6 0 0 1 9.6 3.6V9.2A3 3 0 1 1 6.4 9.2|${dot(8, 11.6, 1.4)}|M8 7V11`,
  'video': `${box(1.6, 4.2, 8.8, 7.6, 1.9)}|M10.6 7.4L14.4 5.2V10.8L10.6 8.6`,
  'video.fill': `#${box(1.4, 4, 8.8, 8, 2)}M11 7L14.6 4.8V11.2L11 9Z`,
  'calendar': own.schedule,
  'calendar.badge.plus': `${own.schedule.split('|')[0]}|M8 8.4V12.4M6 10.4H10`,
  'bookmark.fill': '#M4 2.6A1 1 0 0 1 5 1.6H11A1 1 0 0 1 12 2.6V14.2L8 11.2L4 14.2Z',
  'pin': 'M5.6 2H10.4M6.2 2L5.8 6.6L3.8 9.4H12.2L10.2 6.6L9.8 2M8 9.6V14',
  'pin.fill': '#M5 1.6H11L10.5 6.4L12.8 9.8H3.2L5.5 6.4Z|M8 9.6V14',
  'pencil': 'M10.6 2.8L13.2 5.4L5.4 13.2L2.4 13.6L2.8 10.6Z',
  'square.and.pencil': 'M8 3H4.4A1.8 1.8 0 0 0 2.6 4.8V11.6A1.8 1.8 0 0 0 4.4 13.4H11.2A1.8 1.8 0 0 0 13 11.6V8M12.4 1.8L14.2 3.6L8.4 9.4L6 10L6.6 7.6Z',
  'square.and.arrow.down': 'M8 1.8V9.6M5.2 6.8L8 9.6L10.8 6.8M5 5.4H4.2A1.6 1.6 0 0 0 2.6 7V12.4A1.6 1.6 0 0 0 4.2 14H11.8A1.6 1.6 0 0 0 13.4 12.4V7A1.6 1.6 0 0 0 11.8 5.4H11',
  'link': own.quicklinks,
  'safari': `${ring(8, 8, 6)}|#M10.8 5.2L9 9L5.2 10.8L7 7Z`,
  'globe': `${ring(8, 8, 6)}|M2.2 8H13.8M8 2C5 5 5 11 8 14C11 11 11 5 8 2`,
  'cpu': own.processes,
  'terminal': `${box(1.8, 2.8, 12.4, 10.4, 2)}|M4.6 6L6.8 8L4.6 10M8.4 10.2H11.2`,
  'number': 'M6 2.6L4.6 13.4M11.4 2.6L10 13.4M2.8 5.8H13.4M2.4 10.2H13',
  'equal': 'M3 6H13M3 10H13',
  'play.fill': '#M4.4 2.8A.8 .8 0 0 1 5.6 2.1L13.2 7.3A.8 .8 0 0 1 13.2 8.7L5.6 13.9A.8 .8 0 0 1 4.4 13.2Z',
  'pause.fill': `#${box(3.8, 2.6, 3, 10.8, 1)}${box(9.2, 2.6, 3, 10.8, 1)}`,
  'stop.circle': `${ring(8, 8, 5.8)}|#${box(5.8, 5.8, 4.4, 4.4, .8)}`,
  'record.circle': `${ring(8, 8, 5.8)}|${dot(8, 8, 2.8)}`,
  'arrow.turn.down.right': 'M3 2.6V7.4A2 2 0 0 0 5 9.4H13M9.8 6.2L13 9.4L9.8 12.6',
  'tag': `M2.4 3.4A1 1 0 0 1 3.4 2.4H7.6L13.4 8.2A1.2 1.2 0 0 1 13.4 9.8L9.8 13.4A1.2 1.2 0 0 1 8.2 13.4L2.4 7.6Z|${dot(5.2, 5.2, 1)}`,
  'face.smiling': `${ring(8, 8, 5.8)}|${dot(6, 6.8, .9)}|${dot(10, 6.8, .9)}|M5.4 9.6A3.1 3.1 0 0 0 10.6 9.6`,
  'timer': own.timers,
  'clock': `${ring(8, 8, 5.8)}|M8 4.6V8L10.4 9.6`,
  'speaker.wave.2': own.audio,
  'speaker.slash': own.mute,
  'speaker.plus': `${speaker}|M12 5.8V10.2M9.8 8H14.2`,
  'speaker.minus': `${speaker}|M9.8 8H14.2`,
  'mic': 'M6 4A2 2 0 0 1 10 4V7.6A2 2 0 0 1 6 7.6ZM3.6 7.4A4.4 4.4 0 0 0 12.4 7.4M8 11.8V14.2M5.8 14.2H10.2',
  'headphones': `M2.6 10.4V8A5.4 5.4 0 0 1 13.4 8V10.4|#${box(1.8, 8.8, 3, 5, 1.2)}${box(11.2, 8.8, 3, 5, 1.2)}`,
  'display': `${box(1.8, 2.6, 12.4, 8.4, 1.6)}|M8 11V13.6M5.2 13.6H10.8`,
  'lock.fill': `#${box(3, 6.8, 10, 7, 1.8)}|M5.2 6.8V4.6A2.8 2.8 0 0 1 10.8 4.6V6.8`,
  'key.fill': `${ring(5.4, 10.4, 2.8)}|M7.6 8.2L13.4 2.4M11.4 4.4L13.4 6.4`,
  'checkmark.shield': 'M8 1.8L13 3.6V7.8C13 11 10.8 13.2 8 14.4C5.2 13.2 3 11 3 7.8V3.6ZM5.8 8L7.4 9.6L10.4 6.2',
  'touchid': 'M3 6.4A5.4 5.4 0 0 1 13 6.4M4.6 12.6C3.6 9 5 5.6 8 5.6S12.2 8.4 11.8 11.4M7.2 14C6 10.6 6.6 8.2 8 8.2S9.4 10.8 9.8 13',
  'gearshape': `${ring(8, 8, 2.1)}|M8 1.8V3.6M8 12.4V14.2M1.8 8H3.6M12.4 8H14.2M3.6 3.6L4.9 4.9M11.1 11.1L12.4 12.4M12.4 3.6L11.1 4.9M4.9 11.1L3.6 12.4|${ring(8, 8, 4.4)}`,
  'bell.badge': `M4 11.4V7A4 4 0 0 1 9 3.2M12 7.6V11.4M2.8 11.4H13.2M6.6 13.8H9.4|${dot(12, 4, 1.8)}`,
  'bell.slash.fill': '#M3.8 11.4V7A4.2 4.2 0 0 1 12.2 7V11.4H13.4V12.4H2.6V11.4Z|M6.6 14.2H9.4M2.6 2.6L13.4 13.4',
  'power': own.quit,
  'trash': own.uninstall,
  'macwindow': `${box(1.8, 2.8, 12.4, 10.4, 2)}|M1.8 6H14.2`,
  'rectangle.split.2x1': `${screen}|M8 3V13`,
  'rectangle.split.3x1': `${screen}|M6 3V13M10 3V13`,
  'rectangle.dashed': 'M2 6V5A2 2 0 0 1 4 3H5M7 3H9M11 3H12A2 2 0 0 1 14 5V6M14 10V11A2 2 0 0 1 12 13H11M9 13H7M5 13H4A2 2 0 0 1 2 11V10',
  'rectangle.lefthalf.inset.filled': part(3.4, 4.6, 4.2, 6.8),
  'rectangle.righthalf.inset.filled': part(8.4, 4.6, 4.2, 6.8),
  'rectangle.tophalf.inset.filled': part(3.4, 4.6, 9.2, 3),
  'rectangle.bottomhalf.inset.filled': part(3.4, 8.4, 9.2, 3),
  'rectangle.leadingthird.inset.filled': part(3.4, 4.6, 3, 6.8),
  'rectangle.trailingthird.inset.filled': part(9.6, 4.6, 3, 6.8),
  'rectangle.inset.topleft.filled': part(3.4, 4.6, 4.2, 3),
  'rectangle.inset.topright.filled': part(8.4, 4.6, 4.2, 3),
  'rectangle.inset.bottomleft.filled': part(3.4, 8.4, 4.2, 3),
  'rectangle.inset.bottomright.filled': part(8.4, 8.4, 4.2, 3),
  'rectangle.inset.filled': part(3.4, 4.6, 9.2, 6.8),
  'minus.rectangle': `${screen}|M5.4 8H10.6`,
  'plus.rectangle': `${screen}|M5.6 8H10.4M8 5.6V10.4`,
  'square.grid.2x2': [[2.2, 2.2], [9, 2.2], [2.2, 9], [9, 9]].map(([x, y]) => box(x, y, 4.8, 4.8, 1.2)).join('|'),
  'square.stack.3d.up': 'M8 2L14 5L8 8L2 5ZM2 8L8 11L14 8M2 11L8 14L14 11',
  'app.badge': `M9 2.6H5A2.6 2.6 0 0 0 2.4 5.2V11A2.6 2.6 0 0 0 5 13.6H10.8A2.6 2.6 0 0 0 13.4 11V7|${dot(12.4, 3.6, 2)}`,
  'viewfinder': own['screen-ocr'].split('M5.125')[0],
  'cup.and.saucer': 'M3 4H11.4V8A3.4 3.4 0 0 1 8 11.4H6.4A3.4 3.4 0 0 1 3 8ZM11.4 5H12.4A1.7 1.7 0 0 1 12.4 8.6H11.4M2.6 13.6H11.8',
  'eject.fill': '#M8 2.8L14 9.4H2ZM2.2 11.2H13.8V13H2.2Z',
  'wifi': `M1.8 6.4A9 9 0 0 1 14.2 6.4M4 8.9A5.8 5.8 0 0 1 12 8.9|${dot(8, 11.8, 1.3)}`,
  'dot.radiowaves.left.and.right': `${dot(8, 8, 1.3)}|M5.4 5.4A3.7 3.7 0 0 0 5.4 10.6M10.6 5.4A3.7 3.7 0 0 1 10.6 10.6M3.2 3.4A6.6 6.6 0 0 0 3.2 12.6M12.8 3.4A6.6 6.6 0 0 1 12.8 12.6`,
  'network': `${ring(8, 8, 6)}|M2.2 8H13.8M8 2C5 5 5 11 8 14C11 11 11 5 8 2`,
  'gamecontroller.fill': '#M4.6 4.4H11.4A3.4 3.4 0 0 1 14.6 7.4L15 11A1.9 1.9 0 0 1 11.6 12.2L10.6 10.8H5.4L4.4 12.2A1.9 1.9 0 0 1 1 11L1.4 7.4A3.4 3.4 0 0 1 4.6 4.4Z',
  'paintpalette': `M8 2A6 6 0 1 0 8 14C9.4 14 9.4 12.8 9 12C8.6 10.8 9.4 10 10.6 10H12A2 2 0 0 0 14 8A6 6 0 0 0 8 2Z|${dot(5, 7, .9)}|${dot(7.4, 4.8, .9)}|${dot(10.6, 5.6, .9)}`,
  'circle.lefthalf.filled': `${ring(8, 8, 5.8)}|#M8 2.2A5.8 5.8 0 0 0 8 13.8Z`,
  'chart.pie.fill': '#M7.2 2.6A5.8 5.8 0 1 0 13.4 8.8H7.2ZM8.8 1.4V7.2H14.6A5.8 5.8 0 0 0 8.8 1.4Z',
  'chart.line.uptrend.xyaxis': 'M2.4 2.4V13.6H13.8M4.8 10L7.4 7.2L9.4 8.8L13 4.4',
  'speedometer': `${ring(8, 8, 6)}|M8 8.8L10.8 5.4|${dot(8, 9, 1.1)}`,
  'music.note': `M6.4 11.6V3.6L12.6 2.4V10.2|${dot(4.8, 11.8, 1.8)}|${dot(11, 10.4, 1.8)}`,
  'person.crop.circle': `${ring(8, 8, 6)}|${ring(8, 6.6, 2)}|M4.2 12.4C5 10.6 6.4 10 8 10S11 10.6 11.8 12.4`,
  'envelope': `${box(1.8, 3.4, 12.4, 9.2, 1.8)}|M2.4 4.6L8 9L13.6 4.6`,
  'phone': 'M4.4 2.2L6.4 5.4L5.2 7C5.8 8.6 7.4 10.2 9 10.8L10.6 9.6L13.8 11.6C13.6 13 12.6 13.8 11.4 13.6C6.6 12.8 3.2 9.4 2.4 4.6C2.2 3.4 3 2.4 4.4 2.2Z',
  'message': own.chat.split('M4.85 6.488')[0],
  'character.bubble': own.chat,
  'signature': 'M1.8 11.4C4 11.4 6.4 3 4.8 3S4 12 6.4 10.4L8 8.8L8.6 10.4L10.4 8.6L11 10.2H14',
  'ladybug': `${ring(8, 9, 4.4)}|M8 4.8V13.4M5.8 3L6.8 4.8M10.2 3L9.2 4.8M3.6 7L1.8 6M12.4 7L14.2 6M3.4 10.6H1.6M12.6 10.6H14.4`,
  'keyboard': own.keyboard,
  'capslock': 'M8 2.4L13 7.8H10.4V10.4H5.6V7.8H3ZM5.6 13H10.4',
  'curlybraces': 'M6 2.6C4 2.6 4.6 5 4.4 6.4C4.3 7.4 3.6 8 2.6 8C3.6 8 4.3 8.6 4.4 9.6C4.6 11 4 13.4 6 13.4M10 2.6C12 2.6 11.4 5 11.6 6.4C11.7 7.4 12.4 8 13.4 8C12.4 8 11.7 8.6 11.6 9.6C11.4 11 12 13.4 10 13.4',
  'quote': `${own.chat.split('M4.85 6.488')[0]}|${dot(6.4, 7.4, 1)}|${dot(9.4, 7.4, 1)}`,
}

// Close relatives share a drawing, so every row has a picture.
const kin = [
  [/^switchblade/, 'sb.settings'], [/^doc\.on\.clipboard|clipboard/, 'doc.on.clipboard'], [/^doc|^book/, 'doc.text'], [/^calendar|clock\.badge/, 'calendar'],
  [/^(internaldrive|externaldrive)/, 'internaldrive'], [/^bubble|^message|^plus\.bubble|^questionmark/, 'message'],
  [/^person/, 'person.crop.circle'], [/^terminal/, 'terminal'], [/^speaker/, 'speaker.wave.2'], [/^mic/, 'mic'],
  [/^airpods|^headphones/, 'headphones'], [/^computermouse/, 'gamecontroller.fill'], [/^checkmark\.shield/, 'checkmark.shield'],
  [/^eye\.slash/, 'eye.slash'], [/^bolt\.slash/, 'bolt.slash.fill'], [/^arrow\.clockwise/, 'arrow.clockwise'],
  [/^arrow\.up\.left/, 'arrow.up.left.and.arrow.down.right'], [/^arrow\.up\.and\.down/, 'arrow.up.and.down'], [/^arrow\.up/, 'arrow.up.right'],
  [/^rectangle\.portrait|^door/, 'arrow.right'], [/^(rectangle\.stack|rectangle\.3|square\.stack)/, 'square.stack.3d.up'],
  [/^(macwindow|menubar|dock)/, 'macwindow'], [/^playpause/, 'sb.media-play-pause'], [/^stop/, 'stop.circle'], [/^trash/, 'trash'],
  [/^equal/, 'equal'], [/^clock/, 'clock'], [/^gauge/, 'speedometer'], [/^tag/, 'tag'], [/^number/, 'number'], [/^link/, 'link'], [/^text\.viewfinder/, 'viewfinder'], [/^list/, 'list.bullet'],
  [/^square/, 'square.grid.2x2'], [/^github\.com|^npmjs|^docs\.rs|^developer\.mozilla|^stackoverflow/, 'chevron.left.forwardslash.chevron.right'],
  [/^x\.com/, 'quote'], [/^youtube\.com/, 'play.fill'], [/^maps\./, 'location.fill'], [/\.(com|org|net|dev|io|rs)$/, 'globe'],
]
const drawing = name => symbols[name] ?? (name.startsWith('sb.') && own[name.slice(3)]) ?? null
export const known = name => /^cloud|^sun|^moon|^snow|^switchblade\.mark/.test(name) || !!drawing(name) || kin.some(([test]) => test.test(name))
const find = name => drawing(name) || drawing(kin.find(([test]) => test.test(name))?.[1] ?? '') || ring(8, 8, 4.4)

const cache = new Map()
function parts(name) {
  let list = cache.get(name)
  if (!list) cache.set(name, list = find(name).split('|').map(p => p[0] === '#' ? [new Path2D(p.slice(1)), true] : [new Path2D(p), false]))
  return list
}

let mark
const paths = {}
const path = d => paths[d] ??= new Path2D(d)

// Weather symbols keep their own colors, as the system's multicolor set does.
function weather(c, name, ink, multicolor) {
  const sun = multicolor ? '#FFD60A' : ink, white = multicolor ? '#fff' : ink, rain = multicolor ? '#4FB4FF' : ink
  const rays = (x, y, r, from, to) => {
    c.beginPath()
    for (let i = 0; i < 8; i++) {
      const a = i * Math.PI / 4, cx = Math.cos(a), cy = Math.sin(a)
      c.moveTo(x + cx * from, y + cy * from)
      c.lineTo(x + cx * to, y + cy * to)
    }
    c.strokeStyle = sun
    c.stroke()
    c.beginPath()
    c.arc(x, y, r, 0, 7)
    if (multicolor || name.endsWith('.fill')) { c.fillStyle = sun; c.fill() } else c.stroke()
  }
  if (name.startsWith('sun')) return rays(8, 8, 2.9, 5, 6.7)
  if (name.startsWith('moon')) { c.fillStyle = ink; return c.fill(path('M8.4 1.8A5.8 5.8 0 1 0 14.2 7.6A4.5 4.5 0 0 1 8.4 1.8Z')) }
  if (name.includes('sun')) rays(10.8, 5.4, 2.4, 3.9, 5.2)
  if (name.includes('moon')) { c.fillStyle = white; c.fill(path('M11.4 1.4A3.6 3.6 0 1 0 15.6 5.8A3 3 0 0 1 11.4 1.4Z')) }
  c.save()
  const wet = /rain|drizzle|snow|bolt|sleet|hail/.test(name)
  if (/sun|moon/.test(name)) { c.translate(-1.2, 2.2); c.scale(.92, .92) } else if (wet) c.translate(0, -2.4)
  const shape = path(cloud)
  // A gap between the cloud and whatever is behind it.
  c.globalCompositeOperation = 'destination-out'
  c.lineWidth = 2.6
  c.stroke(shape)
  c.fill(shape)
  c.globalCompositeOperation = 'source-over'
  c.lineWidth = 1.2
  if (multicolor || name.endsWith('.fill')) { c.fillStyle = white; c.fill(shape) } else { c.strokeStyle = ink; c.stroke(shape) }
  if (wet) {
    c.strokeStyle = rain
    c.stroke(path(name.includes('heavy') ? 'M4.8 14.4L4 16.6M7.2 14.4L6.2 17.2M9.6 14.4L8.8 16.6M12 14.4L11 17.2' : 'M5.4 14.6L4.8 16.4M8.2 14.6L7.6 16.4M11 14.6L10.4 16.4'))
  }
  c.restore()
}

// System symbols don't fill their point size evenly. These match the app's captures.
const scaleOf = name => name.startsWith('sb.') || /circle|^arrow\.up\.forward\.app|^play\.fill/.test(name) ? 1
  : /^chevron\.(left|right)$/.test(name) ? 1.2 : name.startsWith('video') ? .76 : .86

/** Draws a symbol centered on the origin at a point size. */
export function symbol(c, name, size, ink, multicolor = false) {
  c.save()
  if (name === 'switchblade.mark') {
    c.scale(size / 24, size / 24)
    c.translate(.16, -.16)
    c.rotate(-Math.PI / 4)
    c.fillStyle = ink
    mark ??= new Path2D('M-12.5 -1.78 L-11.82 -2.46 H-3.78 L-3.11 -3.07 H-.52 L.1 -2.46 V1.78 L-.58 2.46 H-11.82 L-12.5 1.78ZM1.42 -1.99 H3.58 Q4.10 -.38 5.6 -.38 Q7.1 -.38 7.62 -1.99 H8 C10.35 -1.99 12.35 -1.05 14.1 0 C12.35 1.05 10.35 1.99 7.8 1.99 H1.42 Z')
    c.fill(mark, 'evenodd')
    return c.restore()
  }
  const chevron = /^chevron\.(left|right)$/.test(name), k = size / 12.6 * scaleOf(name)
  c.scale(k, k)
  c.translate(-8, -8)
  c.lineWidth = chevron ? 1.7 : 1.3
  c.lineCap = c.lineJoin = 'round'
  if (/^(cloud|sun|moon|snow)/.test(name)) {
    weather(c, name, ink, multicolor)
    return c.restore()
  }
  c.fillStyle = c.strokeStyle = ink
  for (const [p, fill] of parts(name)) fill ? c.fill(p, 'evenodd') : c.stroke(p)
  c.restore()
}

// App icons on a 100 point tile.
const tile = path(box(0, 0, 100, 100, 23))
const shade = (c, a, b, y0 = 0, y1 = 100) => {
  const g = c.createLinearGradient(0, y0, 0, y1)
  g.addColorStop(0, a)
  g.addColorStop(1, b)
  return g
}
const line = (c, d, ink, w) => { c.strokeStyle = ink; c.lineWidth = w; c.stroke(path(d)) }
const spot = (c, x, y, r, ink) => { c.fillStyle = ink; c.beginPath(); c.arc(x, y, r, 0, 7); c.fill() }
const art = {
  Notes(c) {
    c.fillStyle = shade(c, '#FFFFFF', '#EDEDEE'); c.fillRect(0, 0, 100, 100)
    c.fillStyle = shade(c, '#FFDD55', '#F2C02B', 0, 26); c.fillRect(0, 0, 100, 25)
    c.fillStyle = '#D9A91C'; c.fillRect(0, 25, 100, 1.4)
    for (let x = 5; x < 100; x += 6) spot(c, x, 31, 1.1, '#C9C9CB')
    line(c, 'M12 51H88M12 74H88', '#C3C3C6', 2.6)
  },
  Terminal(c) {
    c.fillStyle = shade(c, '#2B2B2D', '#121213'); c.fillRect(0, 0, 100, 100)
    line(c, 'M20 25L34 35L20 45', '#F2F2F3', 6)
    line(c, 'M41 47H58', '#F2F2F3', 5)
  },
  'System Settings'(c) {
    c.fillStyle = shade(c, '#A3A3A8', '#6A6A70'); c.fillRect(0, 0, 100, 100)
    c.save(); c.translate(50, 50)
    c.fillStyle = '#ECECEE'
    for (let i = 0; i < 24; i++) { c.rotate(Math.PI / 12); c.fillRect(-2.7, -39, 5.4, 8) }
    c.beginPath(); c.arc(0, 0, 34, 0, 7); c.arc(0, 0, 24.5, 0, 7, true); c.fill()
    for (let i = 0; i < 3; i++) { c.rotate(Math.PI * 2 / 3); c.fillRect(-3.2, -27, 6.4, 22) }
    c.beginPath(); c.arc(0, 0, 9, 0, 7); c.fill()
    spot(c, 0, 0, 4, '#77777C')
    c.restore()
  },
  'Activity Monitor'(c) {
    c.fillStyle = shade(c, '#232625', '#101211'); c.fillRect(0, 0, 100, 100)
    line(c, 'M20 0V100M40 0V100M60 0V100M80 0V100M0 25H100M0 50H100M0 75H100', 'rgba(255,255,255,.07)', 1.4)
    line(c, 'M0 57H12C16 57 17 20 20 17C24 14 25 82 29 80C33 78 34 57 41 57C47 57 48 44 54 45C60 46 60 62 67 60C73 58 74 51 80 55H92', '#5BE08A', 4.4)
    spot(c, 92, 57, 4, '#D8FFE5')
  },
  Calendar(c) {
    c.fillStyle = shade(c, '#FFFFFF', '#EFEFF0'); c.fillRect(0, 0, 100, 100)
    c.fillStyle = shade(c, '#FF5A55', '#EB3B37', 0, 27); c.fillRect(0, 0, 100, 27)
    for (let i = 3; i < 26; i++) {
      const x = 17 + i % 7 * 11, y = 42 + (i / 7 | 0) * 13.4
      spot(c, x, y, i === 18 ? 6 : 2.6, i === 18 ? '#EF413D' : '#55555A')
    }
  },
  Calculator(c) {
    c.fillStyle = shade(c, '#E4E4E6', '#B9B9BD'); c.fillRect(0, 0, 100, 100)
    c.fillStyle = '#2B2B2E'; c.fill(path(box(25, 11, 50, 78, 9)))
    c.fillStyle = '#7C7F80'; c.fill(path(box(31, 18, 38, 15, 3)))
    for (let i = 0; i < 9; i++) spot(c, 36.5 + i % 3 * 13.5, 46 + (i / 3 | 0) * 14, 4.7, i % 3 === 2 ? '#FF9A1F' : '#D2D2D4')
  },
  Clock(c) {
    c.fillStyle = shade(c, '#FFFFFF', '#ECECEE'); c.fillRect(0, 0, 100, 100)
    c.save(); c.translate(50, 50)
    for (let i = 0; i < 12; i++) { c.fillStyle = i % 3 ? '#9A9A9E' : '#3A3A3D'; c.fillRect(-1.3, -43, 2.6, i % 3 ? 8 : 11); c.rotate(Math.PI / 6) }
    c.lineCap = 'round'
    line(c, 'M0 0L-19 -14M0 0L29 -20', '#151517', 5)
    line(c, 'M0 -10V34', '#FF9500', 2.4)
    spot(c, 0, 0, 4, '#FF9500')
    c.restore()
  },
  Preview(c) {
    c.fillStyle = shade(c, '#FFFFFF', '#E8EAEE'); c.fillRect(0, 0, 100, 100)
    c.save(); c.clip(path(box(12, 13, 76, 60, 8)))
    c.fillStyle = shade(c, '#3FA2F7', '#BFE3FF', 13, 73); c.fillRect(12, 13, 76, 60)
    spot(c, 32, 30, 6.5, '#FFF3C4')
    c.fillStyle = '#7A5CC8'; c.fill(path('M8 74L36 42L58 74Z'))
    c.fillStyle = '#4F46B0'; c.fill(path('M36 74L64 36L94 74Z'))
    c.restore()
    line(c, 'M70 74L84 88', '#4B4E55', 9)
    spot(c, 58, 62, 19, 'rgba(255,255,255,.42)')
    c.beginPath(); c.arc(58, 62, 19, 0, 7); c.strokeStyle = '#5B5F67'; c.lineWidth = 5.5; c.stroke()
  },
  Dax(c) {
    c.fillStyle = shade(c, '#F0E2CE', '#CBB08F'); c.fillRect(0, 0, 100, 100)
    const skin = shade(c, '#C98C60', '#8F5535', 10, 80)
    for (const x of [21.5, 78.5]) { c.fillStyle = '#A5653F'; c.beginPath(); c.ellipse(x, 53, 6, 10, 0, 0, 7); c.fill() }
    c.fillStyle = skin; c.fill(path('M50 8C68 8 77.5 21 77.5 40C77.5 62 70 86 50 86S22.5 62 22.5 40C22.5 21 32 8 50 8Z'))
    c.save(); c.translate(38, 20); c.rotate(-.5); c.scale(1.7, 1); spot(c, 0, 0, 5.2, 'rgba(255,244,228,.5)'); c.restore()
    c.fillStyle = shade(c, '#1C1512', '#0B0807', 50, 98); c.fill(path('M22 46C25 47 27 52 29 58C34 63 39 59.5 44 57.5Q50 55.5 56 57.5C61 59.5 66 63 71 58C73 52 75 47 78 46C80 66 74 96 50 96S20 66 22 46Z'))
    c.fillStyle = '#B9685A'; c.fill(path('M41 70Q50 67 59 70Q50 77.5 41 70Z'))
    line(c, 'M28.5 34.5Q36 30.5 44 34.5M71.5 34.5Q64 30.5 56 34.5', '#120D0B', 6)
    for (const x of [36.5, 63.5]) {
      c.fillStyle = '#F4ECE2'; c.beginPath(); c.ellipse(x, 43.5, 6.4, 4.2, 0, 0, 7); c.fill()
      spot(c, x, 43.5, 3.7, '#1B0F0A'); spot(c, x - 1.2, 42.2, 1.1, '#fff')
    }
    line(c, 'M50 37V50', 'rgba(255,226,196,.22)', 6)
    line(c, 'M44 53.5Q50 57.5 56 53.5', '#7A4529', 3.4)
  },
  Browser(c) {
    c.fillStyle = shade(c, '#FFFFFF', '#E9E9EB'); c.fillRect(0, 0, 100, 100)
    spot(c, 50, 50, 39, '#2A94F4')
    c.fillStyle = '#F4453C'; c.fill(path('M76 24L56 56L44 44Z'))
    c.fillStyle = '#FFFFFF'; c.fill(path('M24 76L44 44L56 56Z'))
  },
  Folder(c) {
    c.fillStyle = '#3E9AE8'; c.fill(path('M6 24A8 8 0 0 1 14 16H37L47 26H86A8 8 0 0 1 94 34V78A8 8 0 0 1 86 86H14A8 8 0 0 1 6 78Z'))
    c.fillStyle = shade(c, '#7CC4FA', '#4FA9F0', 34, 86); c.fill(path(box(6, 34, 88, 52, 8)))
  },
  File(c) {
    c.fillStyle = shade(c, '#FFFFFF', '#E4E4E7'); c.fill(path('M20 6H60L82 28V88A6 6 0 0 1 76 94H24A6 6 0 0 1 18 88V12A6 6 0 0 1 24 6Z'))
    c.fillStyle = '#CFCFD4'; c.fill(path('M60 6L82 28H66A6 6 0 0 1 60 22Z'))
    line(c, 'M32 46H68M32 58H68M32 70H54', '#B4B4BA', 4)
  },
}

/** Draws the icon for an app, folder or file path inside a square. */
export function appIcon(c, file, x, y, size) {
  const name = file.split('/').pop().replace(/\.app$/, '')
  const loose = !file.endsWith('.app')
  const draw = art[name] ?? (loose ? /\.[a-z0-9]+$/i.test(name) ? art.File : art.Folder : art.Browser)
  c.save()
  c.translate(x + size * .1, y + size * .1)
  c.scale(size * .008, size * .008)
  c.lineCap = c.lineJoin = 'round'
  if (loose) { draw(c); return c.restore() }
  c.save()
  c.clip(tile)
  draw(c)
  c.restore()
  // The light edge and soft shadow every system icon has.
  c.strokeStyle = 'rgba(255,255,255,.14)'
  c.lineWidth = 2
  c.stroke(path(box(1, 1, 98, 98, 22)))
  c.restore()
}