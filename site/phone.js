// The phone in the hero: iDroid's boot animation (idroid-boot.svg, the one the app shows), then
// a small iOS 26 to play with: the lock screen, the Home Screen, sixteen apps, Control Center
// and the frame's side buttons. Without this file the page shows the boot picture in the HTML.
//
// Liquid Glass: elements with class "gl" are glass. Everywhere they blur, saturate and catch
// light on their rims (phone.css); in Chromium, which can run an SVG filter on what is behind
// an element, they also bend it near their edges like a lens (lens() below).
//
// Gestures: swipe up from the bottom edge (or tap the bar) to go home or unlock; swipe down
// from the top edge for Control Center (right half) or the lock screen (left half); swipe right
// from the left edge to go back; long-press an icon to make the icons jiggle.
(function () {
  var phone = document.querySelector(".phone"), screen = phone && phone.querySelector(".screen");
  if (!screen || !screen.animate || !window.PointerEvent) return;
  var root = document.documentElement, still = matchMedia("(prefers-reduced-motion: reduce)").matches;
  var replay = document.querySelector(".replay");
  // idroid-boot.svg (tools/gen_logo.py) tells its story by 3.7 s and blinks at 3.95 s; after
  // that the robot only waits, as the app's does for iOS, until the loop goes dark at 8.4 s.
  // The page plays up to END, at its own pace, by setting the SVG's clock each frame, and the
  // cover fades out with the robot on it.
  var END = 4.1, BOOT = END * 1000;
  var CURVE = "cubic-bezier(.2, .8, .2, 1)";
  var REFRACT = !!navigator.userAgentData; // Chromium: backdrop-filter takes url(#svg-filter)
  var NS = "http://www.w3.org/2000/svg";

  var STR = {
    en: {
      apps: { calendar: "Calendar", photos: "Photos", camera: "Camera", clock: "Clock", weather: "Weather", notes: "Notes", calc: "Calculator",
              settings: "Settings", phone: "Phone", safari: "Safari", messages: "Messages", music: "Music",
              mail: "Mail", maps: "Maps", reminders: "Reminders", store: "App Store" },
      skip: "Tap to skip", open: "Swipe up to open", search: "Search", done: "Done", now: "now",
      notice: ["iDroid", "iOS is up. Switch away and your Android is right there."],
      event: ["Try iDroid", "All day"], noEvents: "No events", week: ["S", "M", "T", "W", "T", "F", "S"],
      focus: "Focus",
      set: { air: "Airplane Mode", wifi: "Wi-Fi", bt: "Bluetooth", cell: "Cellular", general: "General", display: "Display & Brightness", wall: "Wallpaper", battery: "Battery",
             about: "About", update: "Software Update", pct: "Battery Percentage", bright: "Brightness", rate: ["Refresh Rate", "Up to 120 Hz"],
             rateFoot: "iDroid draws iOS with your phone's GPU, at your screen's refresh rate.",
             info: [["Name", "iPhone"], ["iOS Version", "27.2.1"], ["Model Name", "iPhone 14"], ["Runs on", "Android, in iDroid"], ["Processor", "arm64, native"]],
             upToDate: "iOS is up to date" },
      wx: { place: "My Location", cond: "Partly Cloudy", hl: "H:24°  L:16°", now: "Now", hourly: "Hourly forecast", daily: "5-day forecast", today: "Today" },
      note: "Things iDroid gets right\n\n• Opening it is opening an app\n• No flashing, no root, no unlocking\n• iOS code runs straight on the CPU\n• Up to 120 FPS on the phone's GPU\n• Switch away: Android is right there\n\n(Type here: it's a real text box.)",
      calling: "Calling…", photo: "PHOTO",
      web: ["Open an app. You're in <em>iOS</em>.", "iDroid runs iOS on your Android phone, at native speed, without flashing.", "Will my phone run it?"],
      who: "Alex", say: "iMessage",
      thread: [[0, "Wait, is that an iPhone?"], [1, "It's my Android phone. iOS runs in an app."], [0, "Did you have to flash it?"], [1, "No flashing, no root. Switch away and Android is right there."]],
      replies: ["😮", "No way.", "Send me the link!"],
      tracks: [["Green Apple", "The Androids"], ["Native Speed", "No Emulator"], ["120 Hz", "Frame Pacing"]],
      clockTabs: ["World Clock", "Alarms", "Stopwatch", "Timers"], photoTabs: ["Library", "Collections"],
      inbox: "Inbox", mails: [["iDroid", "iOS is ready", "Setup finished. Open the app and you're in iOS: no flashing, no root, nothing changed on your Android.", "9:41 AM"],
                              ["Alex", "Is that an iPhone?", "Saw your phone on the train. It looked exactly like iOS, but you said it was your Android phone…", "Yesterday"],
                              ["Weekly Digest", "What runs natively", "iOS code runs straight on your phone's processor, the same kind an iPhone has. Only the kernel underneath is new.", "Monday"]],
      mapSearch: "Search Maps",
      rem: ["Try iDroid", "Check if my phone can run it", "Free up space for the firmware", "Tell a friend"],
      store: { today: "Today", tag: "APP OF THE DAY", sub: "iOS, running natively on your Android phone", get: "Get", open: "Open", tabs: ["Today", "Games", "Apps", "Search"] }
    },
    zh: {
      apps: { calendar: "日历", photos: "照片", camera: "相机", clock: "时钟", weather: "天气", notes: "备忘录", calc: "计算器",
              settings: "设置", phone: "电话", safari: "Safari", messages: "信息", music: "音乐",
              mail: "邮件", maps: "地图", reminders: "提醒事项", store: "App Store" },
      skip: "轻点跳过", open: "上滑打开", search: "搜索", done: "完成", now: "现在",
      notice: ["iDroid", "iOS 已启动。切出去，Android 就在那里。"],
      event: ["试试 iDroid", "全天"], noEvents: "没有日程", week: ["日", "一", "二", "三", "四", "五", "六"],
      focus: "专注模式",
      set: { air: "飞行模式", wifi: "无线局域网", bt: "蓝牙", cell: "蜂窝网络", general: "通用", display: "显示与亮度", wall: "墙纸", battery: "电池",
             about: "关于本机", update: "软件更新", pct: "电池百分比", bright: "亮度", rate: ["刷新率", "最高 120 Hz"],
             rateFoot: "iDroid 用手机的 GPU 绘制 iOS，跟随屏幕的刷新率。",
             info: [["名称", "iPhone"], ["iOS 版本", "27.2.1"], ["型号名称", "iPhone 14"], ["运行于", "Android 上的 iDroid"], ["处理器", "arm64，原生运行"]],
             upToDate: "iOS 已是最新版本" },
      wx: { place: "我的位置", cond: "局部多云", hl: "最高 24°  最低 16°", now: "现在", hourly: "每小时预报", daily: "5 天预报", today: "今天" },
      note: "iDroid 做对了什么\n\n• 打开它，就是打开一个 App\n• 不刷机、不 root、不解锁\n• iOS 代码直接跑在处理器上\n• 手机 GPU 渲染，最高 120 FPS\n• 切出去，Android 就在那里\n\n（可以在这里打字，这是真的输入框。）",
      calling: "正在呼叫…", photo: "照片",
      web: ["打开 App，<br>就是 <em>iOS</em>。", "iDroid 在你的 Android 手机上运行 iOS：原生速度，无需刷机。", "我的手机能跑吗？"],
      who: "阿杰", say: "iMessage 信息",
      thread: [[0, "等等，这是 iPhone？"], [1, "是我的 Android 手机，iOS 跑在一个 App 里。"], [0, "要刷机吗？"], [1, "不刷机，不 root。切出去就回到 Android。"]],
      replies: ["😮", "真的假的", "链接发我！"],
      tracks: [["青苹果", "安卓机器人"], ["原生速度", "没有模拟器"], ["120 Hz", "帧率乐队"]],
      clockTabs: ["世界时钟", "闹钟", "秒表", "计时器"], photoTabs: ["图库", "精选集"],
      inbox: "收件箱", mails: [["iDroid", "iOS 已就绪", "设置完成。打开 App 就是 iOS：不刷机、不 root，你的 Android 没有任何改动。", "上午 9:41"],
                              ["阿杰", "那是 iPhone 吗？", "在地铁上看到你的手机，看起来就是 iOS，可你说那是你的 Android 手机……", "昨天"],
                              ["每周摘要", "什么在原生运行", "iOS 的代码直接跑在你手机的处理器上，和 iPhone 是同一类处理器。只有底下的内核是新写的。", "星期一"]],
      mapSearch: "搜索地图",
      rem: ["试试 iDroid", "看看我的手机能不能跑", "给固件腾出空间", "告诉朋友"],
      store: { today: "Today", tag: "今日 App", sub: "在你的 Android 手机上原生运行 iOS", get: "获取", open: "打开", tabs: ["Today", "游戏", "App", "搜索"] }
    }
  };

  // UI glyphs on a 24-unit grid; strokes take the current colour, class "f" fills with it.
  var G = {
    camera: '<path d="M4 8.5h3.2L9 6h6l1.8 2.5H20v10H4z"/><circle cx="12" cy="13.2" r="3.3"/>',
    globe: '<circle cx="12" cy="12" r="8"/><path d="M4 12h16M12 4c2.7 2.6 2.7 13.4 0 16M12 4c-2.7 2.6-2.7 13.4 0 16"/>',
    sun: '<circle cx="12" cy="12" r="4.2" fill="#FFD60A" stroke="none"/><path stroke="#FFD60A" d="M12 2.5v2.4M12 19.1v2.4M2.5 12h2.4M19.1 12h2.4M5.3 5.3L7 7M17 17l1.7 1.7M5.3 18.7L7 17M17 7l1.7-1.7"/>',
    part: '<circle cx="9" cy="9" r="3.8" fill="#FFD60A" stroke="none"/><path fill="#fff" stroke="none" d="M8.5 19.5h9a3.6 3.6 0 0 0 .3-7.2 5.2 5.2 0 0 0-9.8 1.4 2.9 2.9 0 0 0 .5 5.8z"/>',
    cloud: '<path fill="#fff" stroke="none" d="M7 18.5h10.5a4 4 0 0 0 .4-8 5.5 5.5 0 0 0-10.5 1.6A3.2 3.2 0 0 0 7 18.5z"/>',
    air: '<path class="f" d="M10.6 3.6c0-.8.6-1.4 1.4-1.4s1.4.6 1.4 1.4V9l7 4.2v2l-7-2.1v4.6l2 1.5v1.5L12 19.9l-3.4.8v-1.5l2-1.5v-4.6l-7 2.1v-2l7-4.2z"/>',
    wifi: '<path d="M4 9.5a11.5 11.5 0 0 1 16 0M7 12.7a7 7 0 0 1 10 0M10 15.8a2.8 2.8 0 0 1 4 0"/><circle class="f" cx="12" cy="18.6" r=".9"/>',
    bt: '<path d="M7.5 7.5l9 9-4.5 4V3.5l4.5 4-9 9"/>',
    cell: '<path d="M12 10.5V20M9 7.5a4.3 4.3 0 0 0 0 6M15 7.5a4.3 4.3 0 0 1 0 6M6.3 4.8a8.2 8.2 0 0 0 0 11.4M17.7 4.8a8.2 8.2 0 0 1 0 11.4"/>',
    bright: '<circle cx="12" cy="12" r="4"/><path d="M12 3v2M12 19v2M3 12h2M19 12h2M5.6 5.6L7 7M17 17l1.4 1.4M5.6 18.4L7 17M17 7l1.4-1.4"/>',
    gear: '<circle cx="12" cy="12" r="2.8"/><circle cx="12" cy="12" r="6.4"/><path d="M12 3.2v2.4M12 18.4v2.4M3.2 12h2.4M18.4 12h2.4M5.8 5.8l1.7 1.7M16.5 16.5l1.7 1.7M5.8 18.2l1.7-1.7M16.5 7.5l1.7-1.7"/>',
    flower: '<circle cx="12" cy="7.5" r="2.6"/><circle cx="12" cy="16.5" r="2.6"/><circle cx="7.5" cy="12" r="2.6"/><circle cx="16.5" cy="12" r="2.6"/>',
    battery: '<rect x="3.5" y="8" width="15" height="8" rx="2"/><path d="M21 11v2"/><rect class="f" x="5.5" y="10" width="9" height="4" rx=".8"/>',
    rot: '<path d="M18.5 9a7.5 7.5 0 1 0 .8 5"/><path d="M19.5 4.5V9h-4.5"/><rect x="9.5" y="11.5" width="5" height="4" rx=".8"/><path d="M10.5 11.5v-1.2a1.5 1.5 0 0 1 3 0v1.2"/>',
    bell: '<path d="M6 16v-5a6 6 0 0 1 12 0v5l1.5 1.5h-15zM10 20a2 2 0 0 0 4 0"/>',
    moon: '<path class="f" d="M14.5 3.5a8.5 8.5 0 1 0 6 13.3A7 7 0 0 1 14.5 3.5z"/>',
    torch: '<path d="M8 3.5h8v3l-2 3.5v10h-4V10L8 6.5zM8 6.5h8M12 13v2"/>',
    timer: '<circle cx="12" cy="13" r="7.5"/><path d="M12 13V9M10 3h4"/>',
    alarm: '<circle cx="12" cy="13" r="7"/><path d="M12 9.5V13l2.5 1.5M5 4.5L3 6.5M19 4.5l2 2"/>',
    watch: '<circle cx="12" cy="13.5" r="7"/><path d="M12 13.5V10M10 3.5h4M12 3.5v3"/>',
    calc: '<rect x="5.5" y="3.5" width="13" height="17" rx="2.5"/><path d="M8.5 7.5h7M8.5 12h.01M12 12h.01M15.5 12h.01M8.5 16h.01M12 16h.01M15.5 16h.01"/>',
    speaker: '<path d="M4 9.5h3.5L12 6v12l-4.5-3.5H4z"/><path d="M15.5 9.5a3.5 3.5 0 0 1 0 5"/>',
    lock: '<rect x="5" y="11" width="14" height="10" rx="2"/><path d="M8 11V8a4 4 0 0 1 8 0v3"/>',
    flip: '<path d="M4 8.5h3.2L9 6h6l1.8 2.5H20v10H4z"/><path d="M9 13a3 3 0 0 1 5.2-2M15 13a3 3 0 0 1-5.2 2M14.5 9.3v1.9h-1.9M9.5 16.7v-1.9h1.9"/>',
    up: '<path d="M12 19V5M6 11l6-6 6 6"/>', plus: '<path d="M12 5v14M5 12h14"/>', mic: '<rect x="9" y="3.5" width="6" height="11" rx="3"/><path d="M6 11.5a6 6 0 0 0 12 0M12 17.5V21"/>',
    play: '<path class="f" d="M8 5.5v13l11-6.5z"/>', pause: '<path class="f" d="M7 5h3.5v14H7zM13.5 5H17v14h-3.5z"/>',
    prev: '<path class="f" d="M11.5 6v12L3 12zM20.5 6v12L12 12z"/>', next: '<path class="f" d="M12.5 6v12L21 12zM3.5 6v12L12 12z"/>',
    back: '<path d="M14.5 5l-7 7 7 7"/>', chev: '<path d="M9 5l7 7-7 7"/>', search: '<circle cx="10.5" cy="10.5" r="6.5"/><path d="M20 20l-4.5-4.5"/>',
    more: '<circle class="f" cx="6" cy="12" r="1.6"/><circle class="f" cx="12" cy="12" r="1.6"/><circle class="f" cx="18" cy="12" r="1.6"/>',
    nav: '<path class="f" d="M20 4L4 11.2l7 1.8 1.8 7z"/>', layers: '<path d="M12 4l8.5 4.5L12 13 3.5 8.5zM3.5 12.5L12 17l8.5-4.5M3.5 16.5L12 21l8.5-4.5"/>',
    pencil: '<path d="M5 19l1-4L15.5 5.5a2 2 0 0 1 3 3L9 18z"/>',
    today: '<rect x="4.5" y="4.5" width="15" height="15" rx="3"/><path d="M8 9h8M8 13h5"/>',
    games: '<path d="M7 8h10a4 4 0 0 1 4 4.5l-.6 3.5a2.5 2.5 0 0 1-4.3 1.2L14.5 15h-5l-1.6 2.2A2.5 2.5 0 0 1 3.6 16L3 12.5A4 4 0 0 1 7 8z"/><path d="M8 11v3M6.5 12.5h3"/>',
    stack: '<rect x="4" y="4" width="7" height="7" rx="2"/><rect x="13" y="4" width="7" height="7" rx="2"/><rect x="4" y="13" width="7" height="7" rx="2"/><rect x="13" y="13" width="7" height="7" rx="2"/>'
  };
  function ic(name, cls) { return '<svg viewBox="0 0 24 24" class="g' + (cls ? " " + cls : "") + '" aria-hidden="true">' + G[name] + "</svg>"; }

  // ---------- the app icons, drawn on a 60-unit square after iOS 26's ----------
  var GRAD = {
    set: ["#F4F5F7", "#B2B5BC"], gear: ["#83868E", "#3A3C42"], saf: ["#FFFFFF", "#E3E6EC"], dial: ["#63D5FF", "#0B5CF0", 1],
    grn: ["#76F785", "#19BF33"], mus: ["#FF6B87", "#F71D3B"], cam: ["#F5F5F7", "#BABCC2"], wx: ["#4FB3FF", "#1758D6"], sun: ["#FFEB70", "#FFB300"],
    note: ["#FFE680", "#FFC72C"], calc: ["#3C3C3F", "#060607"], blue: ["#36BBFF", "#0B5FF0"], wht: ["#FFFFFF", "#ECEDF1"], lens: ["#4A4A4E", "#111"]
  };
  var DEFS = Object.keys(GRAD).map(function (k) {
    var g = GRAD[k];
    return '<linearGradient id="pi-' + k + '" x1="0" y1="0" x2="' + (g[2] ? 1 : 0) + '" y2="1"><stop offset="0" stop-color="' + g[0] + '"/><stop offset="1" stop-color="' + g[1] + '"/></linearGradient>';
  }).join("");
  function f2(n) { return Math.round(n * 100) / 100; }
  function cog(cx, cy, n, ro, ri) {
    var d = "", k = n * 4;
    for (var i = 0; i < k; i++) { var a = (i + .5) / k * 2 * Math.PI, r = i % 4 < 2 ? ro : ri; d += (i ? "L" : "M") + f2(cx + r * Math.cos(a)) + " " + f2(cy + r * Math.sin(a)); }
    return d + "Z";
  }
  function clockFace(d, r, num) {
    var s = '<circle cx="30" cy="30" r="' + r + '" fill="#fff"/>';
    if (num) for (var i = 1; i <= 12; i++) { var a = i * Math.PI / 6; s += '<text x="' + f2(30 + r * .74 * Math.sin(a)) + '" y="' + f2(30 - r * .74 * Math.cos(a) + 2.4) + '" font-size="6.6" font-weight="600" text-anchor="middle" fill="#111" font-family="-apple-system,system-ui,sans-serif">' + i + "</text>"; }
    var m = d.getMinutes(), hr = d.getHours() % 12 + m / 60;
    return s + '<g stroke="#111" stroke-linecap="round"><path stroke-width="2.6" d="M30 30V' + f2(30 - r * .48) + '" transform="rotate(' + f2(hr * 30) + ' 30 30)"/><path stroke-width="1.8" d="M30 30V' + f2(30 - r * .72) + '" transform="rotate(' + m * 6 + ' 30 30)"/></g>' +
      '<path stroke="#FF9500" stroke-width=".9" stroke-linecap="round" d="M30 34V' + f2(30 - r * .8) + '" transform="rotate(' + d.getSeconds() * 6 + ' 30 30)"/><circle cx="30" cy="30" r="1.6" fill="#FF9500"/>';
  }
  var ART = {
    settings: function () {
      return '<rect width="60" height="60" fill="url(#pi-set)"/><path d="' + cog(30, 30, 18, 23.5, 20) + '" fill="url(#pi-gear)"/><circle cx="30" cy="30" r="16.5" fill="#D9DBE0"/>' +
        '<path d="' + cog(30, 30, 9, 13.5, 11) + '" fill="url(#pi-gear)"/><circle cx="30" cy="30" r="5" fill="#D9DBE0"/><circle cx="30" cy="30" r="2.4" fill="url(#pi-gear)"/>';
    },
    safari: function () {
      var t = "";
      for (var i = 0; i < 48; i++) t += '<path d="M30 ' + (i % 4 ? 8.6 : 8) + "V" + (i % 4 ? 10.4 : 11.4) + '" transform="rotate(' + i * 7.5 + ' 30 30)"/>';
      return '<rect width="60" height="60" fill="url(#pi-saf)"/><circle cx="30" cy="30" r="23.5" fill="url(#pi-dial)"/><g stroke="#fff" stroke-width=".75" opacity=".9">' + t + "</g>" +
        '<path d="M44 16L32.3 32.3 27.7 27.7z" fill="#FF3B30"/><path d="M16 44l11.7-16.3 4.6 4.6z" fill="#fff"/><circle cx="30" cy="30" r="1.3" fill="#fff"/>';
    },
    photos: function () {
      var c = ["#FFCC00", "#FF9500", "#FF3B30", "#FF2D92", "#AF52DE", "#3478F6", "#32C5D2", "#34C759"], s = '<rect width="60" height="60" fill="#fff"/><g style="mix-blend-mode:multiply" opacity=".88">';
      c.forEach(function (col, i) { s += '<ellipse cx="33.5" cy="19" rx="6.8" ry="11.2" fill="' + col + '" transform="rotate(' + i * 45 + ' 30 30)"/>'; });
      return s + "</g>";
    },
    messages: function () {
      return '<rect width="60" height="60" fill="url(#pi-grn)"/><path fill="#fff" d="M30 13.5c-10.8 0-19.5 6.9-19.5 15.4 0 4.9 2.9 9.3 7.4 12.1-.3 2.6-1.6 5-3.7 6.7 3.6-.1 7-1.5 9.5-3.9 2 .4 4.1.6 6.3.6 10.8 0 19.5-6.9 19.5-15.5S40.8 13.5 30 13.5z"/>';
    },
    phone: function () {
      return '<rect width="60" height="60" fill="url(#pi-grn)"/><path fill="#fff" transform="translate(9.5 9.5) scale(1.7)" d="M7.2 4.2l2.3-.5 1.6 3.9-1.6 1.3a10 10 0 0 0 5.6 5.6l1.3-1.6 3.9 1.6-.5 2.3a2 2 0 0 1-2 1.6A14.5 14.5 0 0 1 5.6 6.2a2 2 0 0 1 1.6-2z"/>';
    },
    music: function () {
      return '<rect width="60" height="60" fill="url(#pi-mus)"/><path fill="#fff" transform="translate(8.5 9) scale(1.75)" d="M9.5 6.5l9-2v10.3a2.6 2.6 0 1 1-1.6-2.4V8.2l-5.8 1.3v7.3A2.6 2.6 0 1 1 9.5 14.4z"/>';
    },
    camera: function () {
      return '<rect width="60" height="60" fill="url(#pi-cam)"/><rect x="21" y="14.5" width="18" height="7" rx="2.5" fill="#2C2C2E"/><rect x="9" y="18.5" width="42" height="28" rx="6" fill="#2C2C2E"/>' +
        '<circle cx="30" cy="32.5" r="10.5" fill="#8E8E93"/><circle cx="30" cy="32.5" r="8.3" fill="url(#pi-lens)"/><circle cx="30" cy="32.5" r="4.2" fill="#2A3B66"/><circle cx="27.6" cy="30.2" r="1.6" fill="#fff" opacity=".7"/><circle cx="44.5" cy="24" r="1.7" fill="#FFD60A"/>';
    },
    clock: function () { return '<rect width="60" height="60" fill="#0B0B0C"/>' + clockFace(new Date(), 25, true); },
    weather: function () {
      return '<rect width="60" height="60" fill="url(#pi-wx)"/><circle cx="23" cy="22" r="10.5" fill="url(#pi-sun)"/><path fill="#fff" d="M20.5 45h21a8.2 8.2 0 0 0 1-16.3 11.2 11.2 0 0 0-21.3 3.4 6.5 6.5 0 0 0-.7 12.9z"/>';
    },
    notes: function () {
      var dots = ""; for (var x = 5; x < 60; x += 5) dots += '<circle cx="' + x + '" cy="19.5" r=".9" fill="#C7C7CC"/>';
      return '<rect width="60" height="60" fill="#fff"/><rect width="60" height="17" fill="url(#pi-note)"/>' + dots + '<path d="M8 29.5h44M8 38h44M8 46.5h44" stroke="#D8D8DD" stroke-width="1.1"/>';
    },
    calc: function () {
      return '<rect width="60" height="60" fill="url(#pi-calc)"/><circle cx="20.5" cy="20.5" r="8" fill="#5A5A5F"/><circle cx="39.5" cy="20.5" r="8" fill="#5A5A5F"/><circle cx="20.5" cy="39.5" r="8" fill="#5A5A5F"/><circle cx="39.5" cy="39.5" r="8" fill="#FF9F0A"/>' +
        '<g stroke="#fff" stroke-width="2" stroke-linecap="round"><path d="M16.5 20.5h8M20.5 16.5v8M35.5 20.5h8M17.7 36.7l5.6 5.6M23.3 36.7l-5.6 5.6M35.5 37.3h8M35.5 41.7h8"/></g>';
    },
    store: function () {
      return '<rect width="60" height="60" fill="url(#pi-blue)"/><g stroke="#fff" stroke-width="4.3" stroke-linecap="round"><path d="M31.5 14.5L19 41M28.5 14.5L41 41M15.5 33.5h29"/></g>';
    },
    mail: function () {
      return '<rect width="60" height="60" fill="url(#pi-blue)"/><rect x="11.5" y="17.5" width="37" height="25" rx="3.5" fill="#fff"/><path d="M13 19.5l17 12.5 17-12.5" fill="none" stroke="#2A8CFF" stroke-width="1.6" stroke-linejoin="round"/>';
    },
    maps: function () {
      return '<rect width="60" height="60" fill="#F2EEE3"/><path d="M0 0h27c-2 11-12 15-27 15z" fill="#BFE3A6"/><path d="M60 38c-11 1-17 9-15 22h15z" fill="#93CEF4"/>' +
        '<path d="M-2 27h64M19 -2v64" stroke="#fff" stroke-width="4"/><path d="M-4 52L52 -4" stroke="#F7C948" stroke-width="5"/><path d="M-4 52L52 -4" stroke="#fff" stroke-width="1" stroke-dasharray="3 3"/>' +
        '<path d="M37 21c0-4.2 3.3-7.5 7.5-7.5S52 16.8 52 21c0 5.4-7.5 12.5-7.5 12.5S37 26.4 37 21z" fill="#FF3B30"/><circle cx="44.5" cy="21" r="2.6" fill="#fff"/><circle cx="19" cy="40" r="5" fill="#fff"/><circle cx="19" cy="40" r="3.5" fill="#0A84FF"/>';
    },
    reminders: function () {
      var c = ["#0A84FF", "#FF3B30", "#FF9500"], s = '<rect width="60" height="60" fill="url(#pi-wht)"/>';
      c.forEach(function (col, i) { var y = 17 + i * 13; s += '<circle cx="15" cy="' + y + '" r="4.4" fill="none" stroke="' + col + '" stroke-width="1.8"/><circle cx="15" cy="' + y + '" r="2.4" fill="' + col + '"/><path d="M24 ' + y + 'h26" stroke="#D1D1D6" stroke-width="1.6" stroke-linecap="round"/>'; });
      return s;
    }
  };

  // Wallpapers: a deep gradient with three ribbons across it, so the glass has edges to bend.
  function wave(c) {
    var s = "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 300 650' preserveAspectRatio='xMidYMid slice'><defs>" +
      "<linearGradient id='b' x1='0' y1='0' x2='0' y2='1'><stop offset='0' stop-color='" + c[0] + "'/><stop offset='.55' stop-color='" + c[1] + "'/><stop offset='1' stop-color='" + c[2] + "'/></linearGradient>" +
      "<linearGradient id='a' x1='0' y1='0' x2='1' y2='1'><stop offset='0' stop-color='" + c[3] + "'/><stop offset='1' stop-color='" + c[4] + "'/></linearGradient>" +
      "<linearGradient id='p' x1='0' y1='0' x2='1' y2='0'><stop offset='0' stop-color='" + c[5] + "'/><stop offset='1' stop-color='" + c[6] + "'/></linearGradient>" +
      "<linearGradient id='q' x1='0' y1='0' x2='1' y2='1'><stop offset='0' stop-color='" + c[7] + "'/><stop offset='1' stop-color='" + c[8] + "'/></linearGradient>" +
      "<filter id='s' x='-1' y='-1' width='3' height='3'><feGaussianBlur stdDeviation='18'/></filter></defs>" +
      "<rect width='300' height='650' fill='url(#b)'/><circle cx='235' cy='95' r='80' fill='" + c[3] + "' opacity='.45' filter='url(#s)'/>" +
      "<path d='M-40 215C60 140 170 265 340 170V305C190 385 80 262-40 335Z' fill='url(#a)' opacity='.92'/>" +
      "<path d='M-40 425C70 360 165 475 340 380V520C200 595 90 470-40 545Z' fill='url(#p)' opacity='.94'/>" +
      "<path d='M-40 565C80 520 185 615 340 560V700H-40Z' fill='url(#q)' opacity='.92'/></svg>";
    return "url('data:image/svg+xml," + encodeURIComponent(s).replace(/'/g, "%27") + "') center / cover";
  }
  var WALLS = [
    wave(["#1F6BFF", "#3A2BB8", "#150B4A", "#8BE6FF", "#2D7BFF", "#FF77B4", "#FFA142", "#B98CFF", "#5B3DF5"]),
    wave(["#FF8A3D", "#D9366B", "#3A0F3F", "#FFD36B", "#FF6A3D", "#7A5CFF", "#3BC8FF", "#FF4F8B", "#8A1D6B"]),
    wave(["#0C9E8A", "#0A5470", "#04192A", "#9BFFD9", "#21C5A3", "#FFE27A", "#FF9F45", "#4FA8FF", "#1A3D8F"]),
    wave(["#3A3A3E", "#1C1C1F", "#050506", "#C7C7CC", "#6E6E73", "#8E8E93", "#E5E5EA", "#48484A", "#2C2C2E"])
  ];
  var TILES = ["linear-gradient(135deg,#C9D8FF,#8E6BFF)", "linear-gradient(135deg,#FFD3B8,#FF8A6B)", "linear-gradient(135deg,#B8F0D2,#2FBF71)",
               "linear-gradient(135deg,#F6CFE3,#E56BD6)", "linear-gradient(135deg,#BFE4FA,#0A84FF)", "linear-gradient(135deg,#FFE7A8,#F0A23C)",
               "linear-gradient(135deg,#D9D2FF,#4F7CFF)", "linear-gradient(135deg,#FAD0D0,#C2566B)"];
  var LENGTHS = [214, 187, 242];
  var GRID = ["photos", "camera", "mail", "clock", "maps", "weather", "notes", "reminders", "store", "calendar", "calc", "settings"], DOCK = ["phone", "safari", "messages", "music"];
  // Apps drawn on black or colour, where the status bar stays white.
  var DARK = { calc: 1, camera: 1, weather: 1, music: 1, safari: 1 };

  function h(tag, cls, html) { var e = document.createElement(tag); if (cls) e.className = cls; if (html != null) e.innerHTML = html; return e; }
  function two(n) { return (n < 10 ? "0" : "") + n; }
  function esc(s) { return String(s).replace(/[&<>"]/g, function (c) { return { "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]; }); }
  function loc() { return zh ? "zh-CN" : "en-US"; }
  function hm(d) { return zh ? two(d.getHours()) + ":" + two(d.getMinutes()) : (d.getHours() + 11) % 12 + 1 + ":" + two(d.getMinutes()); }
  function mmss(s) { return Math.floor(s / 60) + ":" + two(Math.floor(s % 60)); }

  // ---------- Liquid Glass: a lens at the rim of each glass element (Chromium) ----------
  var defs = document.createElementNS(NS, "svg");
  defs.setAttribute("aria-hidden", "true");
  defs.style.cssText = "position:absolute;width:0;height:0;overflow:hidden;pointer-events:none";
  defs.innerHTML = "<defs>" + DEFS + "</defs>";
  document.body.appendChild(defs);
  var lenses = {};
  // A displacement map for a rounded rectangle w x h with corner radius r: near the rim each
  // pixel samples from further inside, along the rim's normal, so the backdrop bends inward.
  function lens(w, hh, r) {
    var key = "lg-" + w + "-" + hh + "-" + r;
    if (lenses[key]) return key;
    var cv = document.createElement("canvas"); cv.width = w; cv.height = hh;
    var cx = cv.getContext("2d"), img = cx.createImageData(w, hh), d = img.data, band = Math.min(16, Math.min(w, hh) / 2);
    for (var y = 0; y < hh; y++) for (var x = 0; x < w; x++) {
      var px = x + .5 - w / 2, py = y + .5 - hh / 2, qx = Math.abs(px) - (w / 2 - r), qy = Math.abs(py) - (hh / 2 - r);
      var ox = Math.max(qx, 0), oy = Math.max(qy, 0), len = Math.sqrt(ox * ox + oy * oy);
      var dist = r - len - Math.min(Math.max(qx, qy), 0); // distance in from the rim
      var nx, ny;
      if (len > 0) { nx = ox / len; ny = oy / len; } else if (qx > qy) { nx = 1; ny = 0; } else { nx = 0; ny = 1; }
      nx *= px < 0 ? -1 : 1; ny *= py < 0 ? -1 : 1;
      var t = Math.max(0, Math.min(1, 1 - dist / band)), k = t * t, i = (y * w + x) * 4;
      d[i] = 128 - nx * k * 127; d[i + 1] = 128 - ny * k * 127; d[i + 2] = 128; d[i + 3] = 255;
    }
    cx.putImageData(img, 0, 0);
    var scale = Math.min(34, Math.min(w, hh) * .45);
    defs.firstChild.insertAdjacentHTML("beforeend", '<filter id="' + key + '" x="0" y="0" width="' + w + '" height="' + hh + '" filterUnits="userSpaceOnUse" color-interpolation-filters="sRGB">' +
      '<feImage href="' + cv.toDataURL() + '" x="0" y="0" width="' + w + '" height="' + hh + '" preserveAspectRatio="none" result="m"/>' +
      '<feDisplacementMap in="SourceGraphic" in2="m" scale="' + f2(scale) + '" xChannelSelector="R" yChannelSelector="G"/></filter>');
    lenses[key] = 1;
    return key;
  }
  function glassUp() {
    if (!REFRACT) return;
    os.querySelectorAll(".gl").forEach(function (el) {
      var w = el.offsetWidth, hh = el.offsetHeight;
      if (!w || !hh || el.dataset.lg === w + "x" + hh) return;
      var r = Math.min(parseFloat(getComputedStyle(el).borderTopLeftRadius) || 0, w / 2, hh / 2);
      el.dataset.lg = w + "x" + hh;
      el.style.backdropFilter = "blur(" + (el.classList.contains("lite") ? 5 : 2.5) + "px) url(#" + lens(w, hh, Math.round(r)) + ") saturate(185%) brightness(1.06)";
    });
  }
  function soon() { requestAnimationFrame(glassUp); }

  // ---------- state shared by Settings, Control Center, the lock screen and the status bar ----------
  var st = { air: false, cell: true, wifi: true, bt: true, rot: false, sil: false, foc: false, torch: false, pct: false,
             bright: 1, vol: .5, wall: 0, play: false, track: 0, pos: 0, shots: [], read: {}, rem: {}, got: 0 };
  var zh, T, os = h("div", "os"), cover = h("div", "cover");
  var home, win, lock, cc, sb, hud, off;
  var locked = true, booting = false, open = null, stack = [], timers = [], jig = false;

  function icon(id) {
    var d = new Date(), face;
    if (id === "calendar") face = '<i class="ic cal"><b>' + d.toLocaleDateString(loc(), { weekday: zh ? "long" : "short" }).toUpperCase() + "</b><span>" + d.getDate() + "</span></i>";
    else face = '<i class="ic"><svg viewBox="0 0 60 60" aria-hidden="true">' + ART[id]() + "</svg></i>";
    return '<button class="app" type="button" data-app="' + id + '" aria-label="' + T.apps[id] + '">' + face + "<span>" + T.apps[id] + "</span></button>";
  }

  // ---------- building the screen (again on a language switch) ----------
  function build() {
    zh = root.getAttribute("data-lang") === "zh"; T = STR[zh ? "zh" : "en"];
    stop(); open = null; stack = []; jig = false; os.className = "os";
    var sig = '<svg class="sig" viewBox="0 0 17 10"><rect y="6.5" width="3" height="3.5" rx=".7"/><rect x="4.5" y="4.5" width="3" height="5.5" rx=".7"/><rect x="9" y="2.3" width="3" height="7.7" rx=".7"/><rect x="13.5" width="3" height="10" rx=".7"/></svg>';
    var wf = '<svg class="wf" viewBox="0 0 14 10"><path d="M7 2.2c2 0 3.8.8 5.2 2.1l1.1-1.2A9 9 0 0 0 .7 3.1l1.1 1.2A7.4 7.4 0 0 1 7 2.2zm0 3.1c1.2 0 2.3.5 3.1 1.2l1.1-1.2a6 6 0 0 0-8.4 0l1.1 1.2c.8-.7 1.9-1.2 3.1-1.2zM7 8.3l1.8-1.8a2.6 2.6 0 0 0-3.6 0z"/></svg>';
    var pl = '<svg class="pl" viewBox="2 2 20 20">' + G.air + "</svg>";
    os.innerHTML =
      '<div class="wall"></div>' +
      '<div class="home"><div class="wdg">' +
      '<button class="w-wx" type="button" data-app="weather"><span class="wp">' + T.wx.place + ' <svg viewBox="0 0 24 24">' + G.nav + '</svg></span><b>21°</b><span class="sk">' + ic("part") + T.wx.cond + "</span><small>" + T.wx.hl + "</small></button>" +
      '<button class="w-cal" type="button" data-app="calendar"><em></em><b></b><span>' + T.event[0] + "<small>" + T.event[1] + "</small></span></button></div>" +
      '<div class="apps">' + GRID.map(icon).join("") + '</div><div class="srch gl">' + ic("search") + T.search + "</div>" +
      '<div class="dock gl">' + DOCK.map(icon).join("") + '</div><button class="done gl" type="button">' + T.done + "</button></div>" +
      '<div class="win" hidden></div>' +
      '<div class="lock"><p class="lk-date"></p><p class="lk-time"></p>' +
      '<div class="lk-note gl"><img src="/idroid-logo.svg" alt=""><div><b>' + T.notice[0] + "</b><span>" + T.notice[1] + "</span></div><em>" + T.now + "</em></div>" +
      '<div class="lk-foot"><button class="lk-btn gl" type="button" data-k="torch" aria-label="Flashlight">' + ic("torch") + '</button><span class="lk-hint">' + T.open +
      '</span><button class="lk-btn gl" type="button" data-app="camera" aria-label="' + T.apps.camera + '">' + ic("camera") + "</button></div></div>" +
      '<div class="cc" hidden><div class="ccg">' +
      '<div class="t con gl">' + ["air", "cell", "wifi", "bt"].map(function (k) { return '<button class="rb" type="button" data-k="' + k + '" aria-label="' + T.set[k] + '">' + ic(k) + "</button>"; }).join("") + "</div>" +
      '<div class="t mus gl"><i class="art"></i><b class="mu-t"></b><span class="mu-a"></span><div><button type="button" data-m="prev">' + ic("prev") + '</button><button type="button" data-m="play" class="mu-p"></button><button type="button" data-m="next">' + ic("next") + "</button></div></div>" +
      '<button class="t sq rot gl" type="button" data-k="rot">' + ic("rot") + '</button><button class="t sq sil gl" type="button" data-k="sil">' + ic("bell") + "</button>" +
      '<div class="t sl bri gl" data-s="bright"><i></i>' + ic("bright") + '</div><div class="t sl vol gl" data-s="vol"><i></i>' + ic("speaker") + "</div>" +
      '<button class="t foc gl" type="button" data-k="foc">' + ic("moon") + T.focus + "</button>" +
      '<button class="s gl" type="button" data-k="torch" style="grid-area:s1">' + ic("torch") + '</button><button class="s gl" type="button" data-app="clock" style="grid-area:s2">' + ic("timer") +
      '</button><button class="s gl" type="button" data-app="calc" style="grid-area:s3">' + ic("calc") + '</button><button class="s gl" type="button" data-app="camera" style="grid-area:s4">' + ic("camera") + "</button>" +
      "</div></div>" +
      '<div class="sb"><span class="tm"></span><span class="r">' + pl + sig + wf + '<span class="bat"><i></i><b>100</b></span></span></div>' +
      '<div class="hud gl" hidden><i></i></div>' +
      '<button class="hi" type="button" aria-label="Home"><i></i></button>' +
      '<div class="off" hidden></div>';
    home = os.querySelector(".home"); win = os.querySelector(".win"); lock = os.querySelector(".lock"); cc = os.querySelector(".cc");
    sb = os.querySelector(".sb"); hud = os.querySelector(".hud"); off = os.querySelector(".off");
    lock.hidden = !locked;
    if (!cover.firstChild) cover.innerHTML = '<div class="art"></div><p></p>';
    cover.lastChild.textContent = T.skip;
    sync(); tick(); soon();
  }

  function ink() { os.classList.toggle("ink", !!open && !DARK[open] && !locked && cc.hidden); }
  function sync() {
    os.querySelectorAll("[data-k]").forEach(function (b) {
      b.setAttribute(b.getAttribute("role") === "switch" ? "aria-checked" : "aria-pressed", !!st[b.dataset.k]);
    });
    sb.querySelector(".pl").style.display = st.air ? "" : "none";
    sb.querySelector(".sig").style.display = st.air ? "none" : "";
    sb.querySelector(".wf").style.display = st.wifi ? "" : "none";
    sb.querySelector(".bat b").hidden = !st.pct;
    sb.querySelector(".bat i").style.opacity = st.pct ? .35 : 1;
    os.style.setProperty("--wall", WALLS[st.wall]);
    os.style.filter = st.bright < 1 ? "brightness(" + (.35 + .65 * st.bright) + ")" : "";
    os.querySelectorAll(".sl").forEach(function (s) { s.firstChild.style.height = st[s.dataset.s] * 100 + "%"; });
    os.querySelectorAll(".rng").forEach(function (r) { r.value = st.bright * 100; });
    os.querySelectorAll(".walls button").forEach(function (b, i) { b.classList.toggle("sel", i === st.wall); });
    var tr = T.tracks[st.track];
    os.querySelectorAll(".mu-t").forEach(function (e) { e.textContent = tr[0]; });
    os.querySelectorAll(".mu-a").forEach(function (e) { e.textContent = tr[1]; });
    os.querySelectorAll(".mu-p").forEach(function (e) { e.innerHTML = ic(st.play ? "pause" : "play"); });
    os.querySelectorAll(".art").forEach(function (e) { e.classList.toggle("pause", !st.play); e.style.backgroundImage = art(st.track); });
    ink(); progress();
  }
  function art(i) { return ['url("/idroid-logo.svg")', "linear-gradient(135deg,#0A84FF,#5E5CE6 60%,#BF5AF2)", "linear-gradient(135deg,#FF9F0A,#FF375F)"][i]; }
  function progress() {
    var n = LENGTHS[st.track];
    os.querySelectorAll(".mprog i").forEach(function (e) { e.style.width = st.pos / n * 100 + "%"; });
    os.querySelectorAll(".tms").forEach(function (e) { e.innerHTML = "<span>" + mmss(st.pos) + "</span><span>-" + mmss(n - st.pos) + "</span>"; });
  }

  // Once a second: the clocks, the calendar widget and icon, the song.
  function tick() {
    var d = new Date();
    sb.querySelector(".tm").textContent = hm(d);
    lock.querySelector(".lk-time").textContent = hm(d);
    lock.querySelector(".lk-date").textContent = d.toLocaleDateString(loc(), { weekday: "long", month: "long", day: "numeric" });
    home.querySelector(".w-cal em").textContent = d.toLocaleDateString(loc(), { weekday: "long" });
    home.querySelector(".w-cal b").textContent = d.getDate();
    var c = home.querySelector('.apps [data-app="clock"] svg'); if (c) c.innerHTML = ART.clock();
  }
  setInterval(function () {
    tick();
    if (st.play && ++st.pos >= LENGTHS[st.track]) { st.track = (st.track + 1) % 3; st.pos = 0; sync(); }
    else progress();
  }, 1000);

  // ---------- pages ----------
  function page(title, back, bare) {
    var p = h("div", "pg" + (bare ? " bare" : ""));
    p.dataset.t = title;
    p.innerHTML = '<div class="nav">' + (back ? '<button class="bk gl lite" type="button" aria-label="Back">' + ic("back") + "</button>" : "") + "<b>" + esc(title) + '</b></div><div class="bd"></div>';
    win.appendChild(p); stack.push(p);
    return p.querySelector(".bd");
  }
  function push(title, fill) {
    var prev = stack[stack.length - 1], bd = page(title, true), p = bd.parentNode;
    fill(bd); sync(); soon();
    if (still) return;
    p.animate([{ transform: "translateX(100%)" }, { transform: "none" }], { duration: 340, easing: CURVE });
    prev.animate([{ transform: "none", filter: "none" }, { transform: "translateX(-30%)", filter: "brightness(.85)" }], { duration: 340, easing: CURVE, fill: "forwards" });
  }
  function pop() {
    if (stack.length < 2) return goHome();
    var p = stack.pop(), prev = stack[stack.length - 1];
    prev.getAnimations().forEach(function (a) { a.cancel(); });
    if (still) return p.remove();
    prev.animate([{ transform: "translateX(-30%)", filter: "brightness(.85)" }, { transform: "none", filter: "none" }], { duration: 300, easing: CURVE });
    p.animate([{ transform: "none" }, { transform: "translateX(100%)" }], { duration: 300, easing: CURVE }).onfinish = function () { p.remove(); };
  }
  function grp(rows, foot) { return '<ul class="grp">' + rows.join("") + "</ul>" + (foot ? '<p class="foot">' + foot + "</p>" : ""); }
  function cell(label, tail, o) {
    o = o || {};
    return "<li" + (o.ic ? ' class="i"' : "") + (o.go ? ' data-go="' + o.go + '" data-t="' + esc(label) + '"' : "") + ">" +
      (o.ic ? '<i class="si" style="background:' + o.ic[0] + '">' + ic(o.ic[1]) + "</i>" : "") + "<span>" + esc(label) + "</span>" + (tail || "") + (o.go ? ic("chev", "chev") : "") + "</li>";
  }
  function sw(k) { return '<button type="button" role="switch" data-k="' + k + '" aria-label="' + esc(T.set[k] || k) + '"></button>'; }
  function tabs(names, icons) {
    return '<div class="tb gl lite">' + names.map(function (n, i) { return '<button type="button"' + (i ? "" : ' class="on"') + ">" + ic(icons[i]) + "<span>" + n + "</span></button>"; }).join("") + "</div>";
  }
  function search(text) { return '<div class="sf">' + ic("search") + text + "</div>"; }

  // Settings' deeper pages, opened by rows with data-go.
  var SP = {
    general: function (bd) { bd.innerHTML = grp([cell(T.set.about, "", { go: "about" }), cell(T.set.update, "", { go: "update" })]); },
    about: function (bd) { bd.innerHTML = grp(T.set.info.map(function (r) { return cell(r[0], "<em>" + esc(r[1]) + "</em>"); })); },
    update: function (bd) { bd.innerHTML = '<div class="upd"><img src="/idroid-logo.svg" alt=""><b>iOS 27.2.1</b><span>' + T.set.upToDate + "</span></div>"; },
    display: function (bd) {
      bd.innerHTML = grp(["<li>" + ic("bright", "chev") + '<input class="rng" type="range" min="0" max="100" aria-label="' + T.set.bright + '">' + ic("bright", "chev") + "</li>"]) +
        grp([cell(T.set.rate[0], "<em>" + T.set.rate[1] + "</em>")], T.set.rateFoot);
    },
    wall: function (bd) { bd.innerHTML = '<div class="walls">' + WALLS.map(function (w) { return '<button type="button" style="background:' + w + '"></button>'; }).join("") + "</div>"; },
    battery: function (bd) { bd.innerHTML = grp([cell(T.set.pct, sw("pct"))]); }
  };

  var APPS = {
    settings: function (bd) {
      var S = T.set;
      bd.innerHTML = '<h3 class="lt">' + T.apps.settings + "</h3>" + search(T.search) +
        grp([cell(S.air, sw("air"), { ic: ["#FF9500", "air"] }), cell(S.wifi, sw("wifi"), { ic: ["#007AFF", "wifi"] }), cell(S.bt, sw("bt"), { ic: ["#007AFF", "bt"] }), cell(S.cell, sw("cell"), { ic: ["#34C759", "cell"] })]) +
        grp([cell(S.general, "", { ic: ["#8E8E93", "gear"], go: "general" }), cell(S.display, "", { ic: ["#007AFF", "bright"], go: "display" }),
             cell(S.wall, "", { ic: ["#32ADE6", "flower"], go: "wall" }), cell(S.battery, "", { ic: ["#34C759", "battery"], go: "battery" })]);
    },
    calc: function (bd) {
      var keys = ["AC", "±", "%", "÷", "7", "8", "9", "×", "4", "5", "6", "−", "1", "2", "3", "+", "⌫", "0", ".", "="];
      bd.innerHTML = '<div class="out"><small></small><b>0</b></div><div class="keys">' + keys.map(function (k) {
        return '<button type="button" class="' + (/[÷×−+=]/.test(k) ? "op" : /AC|[±%]/.test(k) ? "fn" : "") + '">' + k + "</button>"; }).join("") + "</div>";
      var cur = "0", acc = null, op = null, fresh = true, out = bd.querySelector(".out b"), hist = bd.querySelector(".out small");
      function fmt(n) { if (!isFinite(n)) return zh ? "错误" : "Error"; var s = String(+n.toPrecision(9)); return s.length > 9 ? n.toExponential(3) : s; }
      function apply(a, o, b) { return o === "+" ? a + b : o === "−" ? a - b : o === "×" ? a * b : b === 0 ? Infinity : a / b; }
      bd.querySelector(".keys").onclick = function (e) {
        var b = e.target.closest("button"); if (!b) return; var k = b.textContent;
        if (/\d/.test(k)) { cur = fresh || cur === "0" ? k : cur.length < 9 ? cur + k : cur; fresh = false; }
        else if (k === ".") { if (fresh) { cur = "0."; fresh = false; } else if (cur.indexOf(".") < 0) cur += "."; }
        else if (k === "AC") { cur = "0"; acc = op = null; fresh = true; hist.textContent = ""; }
        else if (k === "⌫") { cur = fresh || cur.length < 2 ? "0" : cur.slice(0, -1); }
        else if (k === "±") { cur = fmt(-parseFloat(cur)); }
        else if (k === "%") { cur = fmt(parseFloat(cur) / 100); }
        else {
          var v = parseFloat(cur);
          if (op && !fresh) { hist.textContent = fmt(acc) + " " + op + " " + fmt(v); acc = apply(acc, op, v); cur = fmt(acc); }
          else acc = v;
          op = k === "=" ? null : k; fresh = true;
        }
        bd.querySelectorAll(".op").forEach(function (o) { o.classList.toggle("sel", o.textContent === op && fresh); });
        out.textContent = cur.replace("-", "−");
        out.style.fontSize = cur.length > 7 ? "36px" : "";
      };
    },
    clock: function (bd) {
      bd.innerHTML = '<h3 class="lt">' + T.clockTabs[0] + '</h3><div class="dw"><svg viewBox="0 0 60 60"></svg></div><p class="big"></p><p class="day"></p>';
      bd.parentNode.insertAdjacentHTML("beforeend", tabs(T.clockTabs, ["globe", "alarm", "watch", "timer"]));
      var face = bd.querySelector(".dw svg");
      var go = function () {
        var d = new Date(); face.innerHTML = '<circle cx="30" cy="30" r="29.5" fill="#F2F2F7"/>' + clockFace(d, 27, true);
        bd.querySelector(".big").textContent = hm(d) + ":" + two(d.getSeconds());
        bd.querySelector(".day").textContent = d.toLocaleDateString(loc(), { weekday: "long", month: "long", day: "numeric" });
      };
      go(); timers.push(setInterval(go, 1000));
    },
    calendar: function (bd) {
      var d = new Date(), y = d.getFullYear(), m = d.getMonth(), today = d.getDate(), first = new Date(y, m, 1).getDay(), days = new Date(y, m + 1, 0).getDate(), cells = "";
      for (var i = 0; i < first; i++) cells += "<span></span>";
      for (var n = 1; n <= days; n++) cells += '<button type="button" data-d="' + n + '"' + (n === today ? ' class="today"' : "") + ">" + n + "</button>";
      bd.innerHTML = '<h3 class="lt">' + d.toLocaleDateString(loc(), { year: "numeric", month: "long" }) + '</h3><div class="cal">' +
        T.week.map(function (w) { return "<b>" + w + "</b>"; }).join("") + cells + '</div><div class="evt"></div>';
      function pick(n) {
        bd.querySelectorAll(".cal button").forEach(function (b) { b.classList.toggle("sel", +b.dataset.d === n); });
        bd.querySelector(".evt").innerHTML = "<p>" + new Date(y, m, n).toLocaleDateString(loc(), { weekday: "long", month: "long", day: "numeric" }) + "</p>" +
          (n === today ? '<div class="ev"><i></i><div><b>' + T.event[0] + "</b><span>" + T.event[1] + "</span></div></div>" : '<p class="none">' + T.noEvents + "</p>");
      }
      bd.querySelector(".cal").onclick = function (e) { var b = e.target.closest("button"); if (b) pick(+b.dataset.d); };
      pick(today);
    },
    photos: function (bd) {
      var all = st.shots.concat(['url("/idroid-logo.svg")', 'url("/idroid-boot.svg")'], TILES, TILES.slice().reverse());
      bd.innerHTML = '<h3 class="lt">' + T.apps.photos + '</h3><div class="tiles">' + all.map(function (t) { return '<button type="button" style=\'background-image:' + t + "'></button>"; }).join("") + "</div>";
      bd.parentNode.insertAdjacentHTML("beforeend", '<div class="seg gl lite">' + T.photoTabs.map(function (n, i) { return '<button type="button"' + (i ? "" : ' class="on"') + ">" + n + "</button>"; }).join("") + "</div>");
      var view = h("div", "view", "<i></i>"); view.hidden = true; bd.parentNode.appendChild(view);
      bd.querySelector(".tiles").onclick = function (e) {
        var b = e.target.closest("button"); if (!b) return;
        view.firstChild.style.backgroundImage = b.style.backgroundImage; view.hidden = false;
        if (!still) view.firstChild.animate([{ transform: "scale(.4)", opacity: 0 }, { transform: "none", opacity: 1 }], { duration: 260, easing: CURVE });
      };
      view.onclick = function () { view.hidden = true; };
    },
    camera: function (bd) {
      bd.innerHTML = '<div class="finder"></div><p class="mode">' + T.photo + '</p><div class="cbar"><span class="thumb"></span><button class="shutter" type="button" aria-label="Shutter"></button><button class="flip gl" type="button" aria-label="Flip">' + ic("flip") + "</button></div>";
      var f = bd.querySelector(".finder"), th = bd.querySelector(".thumb");
      if (st.shots[0]) th.style.backgroundImage = st.shots[0];
      bd.querySelector(".shutter").onclick = function () {
        var shot = TILES[(st.shots.length * 3 + 1) % TILES.length];
        st.shots.unshift(shot); th.style.backgroundImage = shot;
        if (!still) { f.animate([{ filter: "brightness(4)" }, { filter: "none" }], { duration: 280 }); th.animate([{ transform: "scale(.5)" }, { transform: "none" }], { duration: 250, easing: CURVE }); }
      };
      bd.querySelector(".flip").onclick = function () {
        if (!still) f.animate([{ filter: "blur(10px)" }, { filter: "none" }], { duration: 400 });
        f.classList.toggle("front");
      };
    },
    weather: function (bd) {
      var d = new Date(), hr = d.getHours(), t = [21, 22, 23, 23, 22, 21], sky = ["part", "sun", "sun", "part", "part", "cloud"];
      var dys = [[16, 24, "part"], [15, 23, "sun"], [14, 21, "cloud"], [16, 25, "sun"], [17, 26, "part"]];
      bd.innerHTML = '<div class="wx"><p class="wp">' + T.wx.place + '</p><p class="dg">21°</p><p>' + T.wx.cond + "</p><p>" + T.wx.hl + "</p></div>" +
        '<div class="wc gl"><h6>' + T.wx.hourly + '</h6><div class="hrs">' + t.map(function (v, i) {
          return "<div><span>" + (i ? (zh ? two((hr + i) % 24) + "时" : ((hr + i) % 12 || 12) + ((hr + i) % 24 < 12 ? "AM" : "PM")) : T.wx.now) + "</span>" + ic(sky[i]) + "<b>" + v + "°</b></div>"; }).join("") + "</div></div>" +
        '<div class="wc gl"><h6>' + T.wx.daily + '</h6><ul class="dys">' + dys.map(function (x, i) {
          var day = i ? new Date(d.getTime() + i * 864e5).toLocaleDateString(loc(), { weekday: "short" }) : T.wx.today;
          return "<li><span>" + day + "</span>" + ic(x[2]) + '<span class="lo">' + x[0] + '°</span><span class="bar"><i style="left:' + (x[0] - 13) * 7 + "%;right:" + (28 - x[1]) * 7 + '%"></i></span><span>' + x[1] + "°</span></li>"; }).join("") + "</ul></div>";
    },
    notes: function (bd) {
      bd.innerHTML = "<textarea spellcheck=\"false\" aria-label=\"" + T.apps.notes + "\"></textarea>";
      bd.firstChild.value = T.note;
    },
    phone: function (bd) {
      var L = ["", "ABC", "DEF", "GHI", "JKL", "MNO", "PQRS", "TUV", "WXYZ", "", "+", ""];
      bd.innerHTML = '<p class="num"></p><div class="pad">' + "123456789*0#".split("").map(function (k, i) { return '<button type="button" data-n="' + k + '">' + k + "<small>" + L[i] + "</small></button>"; }).join("") +
        '</div><button class="call" type="button" aria-label="Call"><svg viewBox="0 0 60 60">' + ART.phone().replace(/<rect[^>]*>/, "") + "</svg></button>";
      var num = bd.querySelector(".num"), s = "";
      bd.querySelector(".pad").onclick = function (e) { var b = e.target.closest("button"); if (b && s.length < 15) { s += b.dataset.n; num.className = "num"; num.textContent = s; } };
      bd.querySelector(".call").onclick = function () {
        if (!s) return; num.className = "num calling"; num.textContent = T.calling; s = "";
        timers.push(setTimeout(function () { num.className = "num"; num.textContent = ""; }, 1800));
      };
    },
    safari: function (bd) {
      bd.innerHTML = '<div class="site"><img src="/idroid-logo.svg" alt=""><h4>' + T.web[0] + "</h4><p>" + T.web[1] + '</p><a href="#requirements">' + T.web[2] + " →</a></div>";
      bd.parentNode.insertAdjacentHTML("beforeend", '<div class="sbar"><button class="gl" type="button" aria-label="Back">' + ic("back") + '</button><span class="url gl">' + ic("lock") + 'idroid.run</span><button class="gl" type="button" aria-label="More">' + ic("more") + "</button></div>");
    },
    messages: function (bd) {
      var n = 0, pg = bd.parentNode;
      pg.querySelector(".nav").innerHTML = '<button class="bk gl lite" type="button" aria-label="Back">' + ic("back") + '</button><div class="who"><i>' + T.who.charAt(0) + '</i><b class="gl lite">' + T.who + "</b></div>";
      bd.innerHTML = '<div class="thr">' + T.thread.map(function (m) { return '<p class="bub ' + (m[0] ? "out" : "in") + '">' + esc(m[1]) + "</p>"; }).join("") + "</div>";
      var bar = h("form", "ibar", '<button class="gl lite" type="button" aria-label="Add">' + ic("plus") + '</button><span class="gl lite"><input type="text" maxlength="80" placeholder="' + T.say + '" aria-label="' + T.say + '"><button type="submit" aria-label="Send">' + ic("up") + "</button></span>");
      pg.appendChild(bar);
      var thr = bd.firstChild, input = bar.querySelector("input");
      function say(text, out) {
        var b = h("p", "bub " + (out ? "out" : "in")); b.textContent = text; thr.appendChild(b); bd.scrollTop = bd.scrollHeight;
        if (!still) b.animate([{ transform: "translateY(10px) scale(.9)", opacity: 0 }, { transform: "none", opacity: 1 }], { duration: 220, easing: CURVE });
      }
      bar.onsubmit = function (e) {
        e.preventDefault(); var v = input.value.trim(); if (!v) return; input.value = ""; say(v, true);
        timers.push(setTimeout(function () { say(T.replies[n++ % T.replies.length], false); }, 900));
      };
    },
    music: function (bd) {
      bd.innerHTML = '<div class="art big"></div><div class="mt"><b class="mu-t"></b><span class="mu-a"></span></div><div class="mprog"><i></i></div><div class="tms"></div>' +
        '<div class="ctl"><button type="button" data-m="prev" aria-label="Previous">' + ic("prev") + '</button><button type="button" data-m="play" class="mu-p" aria-label="Play"></button><button type="button" data-m="next" aria-label="Next">' + ic("next") + "</button></div>" +
        '<div class="vl">' + ic("speaker") + '<span class="mprog"><b style="width:55%"></b></span></div>';
    },
    mail: function (bd) {
      bd.innerHTML = '<h3 class="lt">' + T.inbox + "</h3>" + search(T.search) + '<ul class="ml">' + T.mails.map(function (m, i) {
        return '<li data-mail="' + i + '"' + (st.read[i] ? ' class="rd"' : "") + "><i></i><div><p><b>" + esc(m[0]) + "</b><em>" + esc(m[3]) + '</em></p><p class="sj">' + esc(m[1]) + '</p><p class="pv">' + esc(m[2]) + "</p></div></li>"; }).join("") + "</ul>";
      bd.parentNode.insertAdjacentHTML("beforeend", '<button class="fab gl lite" type="button" aria-label="Compose">' + ic("pencil") + "</button>");
      bd.querySelector(".ml").onclick = function (e) {
        var li = e.target.closest("li"); if (!li) return;
        var i = +li.dataset.mail, m = T.mails[i]; st.read[i] = 1; li.classList.add("rd");
        push("", function (sub) { sub.innerHTML = '<div class="msg"><p class="fr"><i>' + esc(m[0].charAt(0)) + "</i><b>" + esc(m[0]) + "</b><em>" + esc(m[3]) + "</em></p><h4>" + esc(m[1]) + "</h4><p>" + esc(m[2]) + "</p></div>"; });
      };
    },
    maps: function (bd) {
      bd.innerHTML = '<svg class="map" viewBox="0 0 300 600" preserveAspectRatio="xMidYMid slice" aria-hidden="true"><rect width="300" height="600" fill="#F2EFE8"/>' +
        '<path d="M0 0h140c-10 60 18 112-32 152S0 176 0 176z" fill="#CBE8BC"/><path d="M196 52h76v92h-76z" fill="#CBE8BC"/><path d="M300 372c-62 10-92 62-82 124s42 82 82 104z" fill="#A9D7F5"/>' +
        '<g fill="none" stroke-linecap="round"><path d="M-10 250H310M-10 470H310M60-10V610M210-10V610M-10 360H180" stroke="#DDD6C8" stroke-width="12"/><path d="M-10 250H310M-10 470H310M60-10V610M210-10V610M-10 360H180" stroke="#fff" stroke-width="9"/>' +
        '<path d="M-10 560L310 120" stroke="#E5B33A" stroke-width="13"/><path d="M-10 560L310 120" stroke="#F8D35C" stroke-width="10"/>' +
        '<path d="M150 330V250H210V150" stroke="#0A84FF" stroke-width="6" stroke-linejoin="round"/></g>' +
        '<path d="M200 128c0-6 4.5-10.5 10.5-10.5S221 122 221 128c0 7.5-10.5 17.5-10.5 17.5S200 135.5 200 128z" fill="#FF3B30"/><circle cx="210.5" cy="128" r="3.6" fill="#fff"/>' +
        '<circle class="pulse" cx="150" cy="330" r="18" fill="#0A84FF" opacity=".18"/><circle cx="150" cy="330" r="8" fill="#fff"/><circle cx="150" cy="330" r="6" fill="#0A84FF"/></svg>';
      bd.parentNode.insertAdjacentHTML("beforeend", '<div class="mtools gl lite"><button type="button" aria-label="Map">' + ic("layers") + '</button><button type="button" class="loc" aria-label="Location">' + ic("nav") + "</button></div>" +
        '<div class="mcard gl lite"><span class="sf">' + ic("search") + "<span>" + T.mapSearch + "</span>" + ic("mic") + "</span></div>");
      bd.parentNode.querySelector(".loc").onclick = function () {
        var p = bd.querySelector(".pulse");
        if (!still) p.animate([{ transform: "scale(.4)", opacity: .6 }, { transform: "scale(2.4)", opacity: 0 }], { duration: 900, easing: "ease-out" });
      };
    },
    reminders: function (bd) {
      bd.innerHTML = '<h3 class="lt">' + T.apps.reminders + '</h3><ul class="rm">' + T.rem.map(function (r, i) {
        return '<li data-r="' + i + '"' + (st.rem[i] ? ' class="on"' : "") + '><button type="button" aria-label="Done"></button><span>' + esc(r) + "</span></li>"; }).join("") + "</ul>";
      bd.querySelector(".rm").onclick = function (e) {
        var b = e.target.closest("li"); if (!b) return;
        st.rem[b.dataset.r] = !st.rem[b.dataset.r]; b.classList.toggle("on", !!st.rem[b.dataset.r]);
      };
    },
    store: function (bd) {
      var S = T.store, d = new Date();
      bd.innerHTML = '<p class="dt">' + d.toLocaleDateString(loc(), { weekday: "long", month: "long", day: "numeric" }) + '</p><h3 class="lt">' + S.today + "</h3>" +
        '<div class="aod"><div class="aod-art"><img src="/idroid-logo.svg" alt=""><p>' + S.tag + "</p><h4>iDroid</h4></div>" +
        '<div class="aod-row"><img src="/idroid-logo.svg" alt=""><div><b>iDroid</b><span>' + S.sub + '</span></div><button class="get" type="button"></button></div></div>';
      bd.parentNode.insertAdjacentHTML("beforeend", tabs(S.tabs, ["today", "games", "stack", "search"]));
      var get = bd.querySelector(".get");
      function draw() { get.className = "get" + (st.got === 1 ? " busy" : ""); get.innerHTML = st.got === 1 ? "<i></i>" : st.got ? S.open : S.get; }
      get.onclick = function () {
        if (st.got === 2) { location.hash = "#start"; return; }
        if (st.got) return;
        st.got = 1; draw();
        timers.push(setTimeout(function () { st.got = 2; draw(); }, 1400));
      };
      if (st.got === 1) st.got = 2;
      draw();
    }
  };

  // ---------- opening and closing apps ----------
  function from(id) {
    var btn = os.querySelector('.home .app[data-app="' + id + '"] .ic');
    var a = btn.getBoundingClientRect(), s = os.getBoundingClientRect(), k = s.width / os.offsetWidth || 1;
    return { x: (a.left - s.left + a.width / 2) / k - os.offsetWidth / 2, y: (a.top - s.top + a.height / 2) / k - os.offsetHeight / 2, s: a.width / s.width };
  }
  function frames(f) {
    return [{ transform: "translate(" + f.x + "px," + f.y + "px) scale(" + f.s + ")", borderRadius: 12 / f.s + "px", opacity: .3 },
            { transform: "none", borderRadius: "36px", opacity: 1 }];
  }
  function stop() { timers.forEach(function (t) { clearTimeout(t); clearInterval(t); }); timers = []; }
  function show(id) {
    if (open || locked || jig || booting) return;
    hideCC();
    open = id; stop(); stack = []; win.textContent = ""; win.className = "win app-" + id + (DARK[id] ? " dark" : ""); win.hidden = false;
    var nav = id === "notes" || id === "messages";
    APPS[id](page(T.apps[id], nav, !nav));
    sync(); soon();
    if (still) return;
    win.animate(frames(from(id)), { duration: 400, easing: CURVE });
    home.animate([{ transform: "none" }, { transform: "scale(.9)" }], { duration: 400, easing: CURVE, fill: "forwards" });
  }
  function goHome() {
    if (!cc.hidden) return hideCC();
    if (jig) return stopJig();
    if (!open) return;
    var id = open; open = null; stop(); ink();
    if (document.activeElement && win.contains(document.activeElement)) document.activeElement.blur();
    var done = function () { if (!open) { win.hidden = true; win.textContent = ""; stack = []; } };
    home.getAnimations().forEach(function (a) { a.cancel(); });
    if (still) return done();
    home.animate([{ transform: "scale(.9)" }, { transform: "none" }], { duration: 340, easing: CURVE });
    win.animate(frames(from(id)).reverse(), { duration: 320, easing: "cubic-bezier(.4, 0, .4, 1)" }).onfinish = done;
  }
  function closeNow() { open = null; stop(); win.hidden = true; win.textContent = ""; stack = []; home.getAnimations().forEach(function (a) { a.cancel(); }); ink(); }
  function startJig() { if (!open && !locked) { jig = true; os.classList.add("jiggle"); soon(); } }
  function stopJig() { jig = false; os.classList.remove("jiggle"); }

  // ---------- lock screen, Control Center, side buttons ----------
  function lockNow(slide) {
    locked = true; hideCC(); stopJig(); ink();
    if (document.activeElement && os.contains(document.activeElement)) document.activeElement.blur();
    lock.getAnimations().forEach(function (a) { a.cancel(); });
    lock.hidden = false; soon();
    if (slide && !still) lock.animate([{ transform: "translateY(-100%)" }, { transform: "none" }], { duration: 420, easing: CURVE });
  }
  function unlock() {
    if (!locked) return; locked = false; ink();
    if (still) { lock.hidden = true; return; }
    lock.animate([{ transform: "none" }, { transform: "translateY(-100%)" }], { duration: 400, easing: "cubic-bezier(.4, 0, .2, 1)" }).onfinish = function () { if (!locked) lock.hidden = true; };
    (open ? win : home).animate([{ transform: "scale(1.08)", opacity: .4 }, { transform: "none", opacity: 1 }], { duration: 460, easing: CURVE });
  }
  function showCC() {
    if (!cc.hidden) return; stopJig(); cc.hidden = false; sync(); soon();
    if (!still) cc.animate([{ opacity: 0, transform: "translateY(-24px)" }, { opacity: 1, transform: "none" }], { duration: 260, easing: CURVE });
  }
  function hideCC() {
    if (cc.hidden) return;
    var end = function () { cc.hidden = true; ink(); };
    if (still) return end();
    cc.animate([{ opacity: 1 }, { opacity: 0, transform: "translateY(-24px)" }], { duration: 200, easing: "ease-in" }).onfinish = end;
  }
  function toggle(k) {
    st[k] = !st[k];
    if (k === "air") { st.wifi = st.cell = !st.air; }
    if ((k === "wifi" || k === "cell") && st[k]) st.air = false;
    sync();
  }
  function music(m) {
    if (m === "play") st.play = !st.play;
    else { st.track = (st.track + (m === "next" ? 1 : 2)) % 3; st.pos = 0; }
    sync();
  }
  function power() {
    if (booting) return;
    if (!off.hidden) return wake();
    lockNow(false); off.hidden = false;
    if (!still) off.animate([{ opacity: 0 }, { opacity: 1 }], { duration: 180 });
  }
  function wake() {
    off.hidden = true;
    if (!still) lock.animate([{ opacity: 0, transform: "scale(1.06)" }, { opacity: 1, transform: "none" }], { duration: 420, easing: CURVE });
  }
  var hudTimer;
  function volume(dir) {
    if (booting || !off.hidden) return;
    st.vol = Math.max(0, Math.min(1, Math.round((st.vol + dir / 16) * 16) / 16)); sync();
    hud.firstChild.style.height = st.vol * 100 + "%"; hud.hidden = false; soon();
    clearTimeout(hudTimer); hudTimer = setTimeout(function () { hud.hidden = true; }, 1300);
  }

  // ---------- input ----------
  var eat = false, g0 = null, slid = null;
  function swallow() { eat = true; setTimeout(function () { eat = false; }, 0); }
  os.addEventListener("click", function (e) {
    if (eat || booting) return;
    var t = e.target, k = t.closest("[data-k]"), a = t.closest("[data-app]"), m = t.closest("[data-m]"), go, tb;
    if (t.closest(".off")) return wake();
    if (t.closest(".sb")) return cc.hidden ? showCC() : hideCC();
    if (t.closest(".hi")) return locked && cc.hidden ? unlock() : goHome();
    if (k) return toggle(k.dataset.k);
    if (m) return music(m.dataset.m);
    if (t.closest(".lock")) { if (!cc.hidden) return; unlock(); if (a) show(a.dataset.app); return; }
    if (a) { if (jig) return; if (!cc.hidden) { hideCC(); if (locked) return; } return show(a.dataset.app); }
    if (t.closest(".cc")) { if (!t.closest(".t, .s")) hideCC(); return; }
    if (t.closest(".done")) return stopJig();
    if (t.closest(".bk")) return pop();
    if ((tb = t.closest(".tb button, .seg button"))) { tb.parentNode.querySelectorAll("button").forEach(function (b) { b.classList.toggle("on", b === tb); }); return; }
    if ((go = t.closest("[data-go]"))) return push(go.dataset.t, SP[go.dataset.go]);
    var w = t.closest(".walls button");
    if (w) { st.wall = Array.prototype.indexOf.call(w.parentNode.children, w); return sync(); }
    if (jig && t.closest(".home")) return stopJig();
  });
  os.addEventListener("input", function (e) { if (e.target.classList.contains("rng")) { st.bright = e.target.value / 100; sync(); } });
  function slide(e) {
    var r = slid.getBoundingClientRect();
    st[slid.dataset.s] = Math.max(0, Math.min(1, (r.bottom - e.clientY) / r.height)); sync();
  }
  os.addEventListener("pointerdown", function (e) {
    if (booting) return;
    slid = e.target.closest(".sl");
    if (slid) { slide(e); return; }
    var r = os.getBoundingClientRect();
    g0 = { x: e.clientX, y: e.clientY, rx: e.clientX - r.left, ry: e.clientY - r.top, w: r.width, h: r.height };
    if (e.target.closest(".home [data-app]") && !open && !locked && !jig) {
      var d = g0;
      d.lp = setTimeout(function () { d.lp = 0; d.held = true; startJig(); }, 550);
    }
  });
  window.addEventListener("pointermove", function (e) {
    if (slid) return slide(e);
    if (g0 && g0.lp && Math.abs(e.clientX - g0.x) + Math.abs(e.clientY - g0.y) > 8) { clearTimeout(g0.lp); g0.lp = 0; }
  });
  window.addEventListener("pointerup", function (e) {
    if (slid) { slid = null; return swallow(); }
    if (!g0) return;
    var d = g0, dx = e.clientX - d.x, dy = e.clientY - d.y, did = true; g0 = null; clearTimeout(d.lp);
    if (d.held) did = true;
    else if (!off.hidden || booting) did = false;
    else if (!cc.hidden && dy < -30) hideCC();
    else if (d.ry < 46 && dy > 30) { if (d.rx < d.w / 2 && !locked && cc.hidden) lockNow(true); else showCC(); }
    else if (locked && cc.hidden && dy < -40) unlock();
    else if (d.ry > d.h - 44 && dy < -30) goHome();
    else if (open && d.rx < 26 && dx > 50 && Math.abs(dy) < 60) pop();
    else did = false;
    if (did) swallow();
  });
  window.addEventListener("pointercancel", function () { slid = null; if (g0) { clearTimeout(g0.lp); g0 = null; } });
  var rz; window.addEventListener("resize", function () { clearTimeout(rz); rz = setTimeout(glassUp, 200); });

  // ---------- boot ----------
  var svgText = null, run = 0;
  var BOOT_SVG = "/idroid-boot.svg";  // by absolute path: the page is also /zh/
  var svgReady = window.fetch ? fetch(BOOT_SVG).then(function (r) { return r.ok ? r.text() : null; }).catch(function () { return null; }) : Promise.resolve(null);
  svgReady.then(function (t) { svgText = t; });
  function boot() {
    var mine = ++run;
    booting = true; closeNow(); stopJig(); cc.hidden = true; off.hidden = true; hud.hidden = true;
    if (document.activeElement && os.contains(document.activeElement)) document.activeElement.blur();
    locked = true; ink(); lock.getAnimations().forEach(function (a) { a.cancel(); }); lock.hidden = false;
    cover.getAnimations().forEach(function (a) { a.cancel(); });
    cover.hidden = false; phone.classList.add("booting");
    var artEl = cover.querySelector(".art"); artEl.textContent = "";
    svgReady.then(function () {
      if (mine !== run) return;
      // Inline, so the animation starts from its first frame on every boot.
      var s = null;
      if (svgText) { artEl.innerHTML = svgText; s = artEl.querySelector("svg"); }
      if (s && s.pauseAnimations) {
        s.pauseAnimations();
        var t0 = performance.now();
        (function frame() {
          if (mine !== run || !booting) return;
          var t = (performance.now() - t0) / BOOT * END;
          s.setCurrentTime(Math.min(t, END));
          if (t < END) requestAnimationFrame(frame); else ready(mine, true);
        })();
      } else {
        // Without an inline SVG the picture runs at its own pace; it is cut off at BOOT.
        if (!s) artEl.innerHTML = '<img src="' + BOOT_SVG + '?' + mine + '" alt="">';
        setTimeout(function () { ready(mine, true); }, BOOT);
      }
    });
  }
  // The cover fades out over 0.45 s: freeze the SVG first, or it plays on (and its loop would
  // bring the robot back) during the fade. It freezes at END, or where it is when skipped.
  function ready(mine, end) {
    if (mine !== run || !booting) return;
    booting = false; phone.classList.remove("booting"); soon();
    var artEl = cover.querySelector(".art"), s = artEl.querySelector("svg");
    if (s && s.pauseAnimations) { if (end) s.setCurrentTime(END); s.pauseAnimations(); }
    else if (end) artEl.textContent = "";
    var fade = cover.animate([{ opacity: 1 }, { opacity: 0 }], { duration: still ? 1 : 450, fill: "forwards" });
    fade.onfinish = function () { if (mine === run) { cover.hidden = true; cover.querySelector(".art").textContent = ""; fade.cancel(); } };
    if (!still) lock.animate([{ transform: "scale(1.12)", opacity: 0 }, { transform: "none", opacity: 1 }], { duration: 800, easing: CURVE });
  }
  cover.addEventListener("click", function () { ready(run); });

  // ---------- start ----------
  screen.textContent = "";
  screen.appendChild(os); screen.appendChild(cover);
  build();
  phone.classList.add("live");
  phone.insertAdjacentHTML("beforeend", '<button class="side vup" type="button" aria-label="Volume up"></button><button class="side vdn" type="button" aria-label="Volume down"></button><button class="side pwr" type="button" aria-label="Side button"></button>');
  phone.querySelector(".pwr").onclick = power;
  phone.querySelector(".vup").onclick = function () { volume(1); };
  phone.querySelector(".vdn").onclick = function () { volume(-1); };
  new MutationObserver(function () {
    if ((root.getAttribute("data-lang") === "zh") !== zh) build();
  }).observe(root, { attributes: true, attributeFilter: ["data-lang"] });
  if (replay) { replay.hidden = false; replay.onclick = boot; }
  if (still) { cover.hidden = true; return; }
  boot();
})();
