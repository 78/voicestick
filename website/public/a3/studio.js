const $ = (id) => document.getElementById(id)
const cv = $('cv'),
  scene = $('scene')
// Keep cached models, board textures and thumbnails on the same hardware revision.
const version = new URL(document.currentScript.src).searchParams.get('v')
const revision = version.split('-')[0]
$('revision').textContent = version.split('-').slice(0, 2).join(' / ')
const asset = (name) => './' + name + '?v=' + version
const params = new URLSearchParams(location.search)
const english = params.get('lang') === 'en'
const tr = (zh, en) => (english ? en : zh)
document.documentElement.lang = tr('zh-CN', 'en')
const paths = {
  box: 'M12 2 2.8 7.2V17l9.2 5 9.2-5V7.2L12 2Zm0 20V12L3 7.2M12 12l9-4.8',
  stack: 'm2 7 10-5 10 5-10 5L2 7Zm0 5 10 5 10-5M2 17l10 5 10-5',
  chip: 'M5 5h14v14H5zM9 9h6v6H9zM9 2v3m6-3v3M9 19v3m6-3v3M2 9h3m-3 6h3m14-6h3m-3 6h3',
  route: 'M6 3v8l7 7v2M12 3v6l6 6h3M16 5a2 2 0 1 0 4 0 2 2 0 1 0-4 0ZM2 18a2 2 0 1 0 4 0 2 2 0 1 0-4 0Z',
  share: 'M12 14V2m-4 4 4-4 4 4M7 9H4v12h16V9h-3',
  arrow: 'M6 18 18 6M6 6h12v12',
  right: 'm9 6 6 6-6 6',
  left: 'm15 6-6 6 6 6',
  spin: 'M19 8c5 2 5 6 0 8s-12 2-16-1c-3-3 0-6 5-7m-2-3 3 3-3 3M12 9v6',
  pause: 'M9 5v14M15 5v14',
  home: 'M3 11a9 9 0 1 1 2 7M3 4v7h7',
  more: 'M4 12h16M12 4v16',
  less: 'M4 12h16',
  full: 'M4 9V4h5m6 0h5v5m0 6v5h-5m-6 0H4v-5',
  close: 'M5 5l14 14M5 19 19 5',
  tick: 'm5 12 5 5 9-10',
  sliders: 'M3 7h4m4 0h10M3 17h10m4 0h4M7 7a2 2 0 1 0 4 0 2 2 0 1 0-4 0m6 10a2 2 0 1 0 4 0 2 2 0 1 0-4 0',
}
const icon = (key) =>
  '<svg aria-hidden="true" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.75"><path d="' +
  paths[key] +
  '"/></svg>'
function tool(id, title, key = id) {
  $(id).title = title
  $(id).setAttribute('aria-label', title)
  $(id).innerHTML = icon(key)
}
function options(parent, labels, action) {
  return labels.map((label, i) => {
    const el = document.createElement('button')
    el.innerHTML = label
    el.onclick = () => action(i)
    parent.append(el)
    return el
  })
}
function select(list, active) {
  list.forEach((item, i) => item.setAttribute('aria-pressed', i === active))
}
$('repo').innerHTML =
  '<svg viewBox="0 0 16 16" aria-hidden="true" fill="currentColor"><path d="M8 0a8 8 0 0 0-2.53 15.59c.4.07.55-.17.55-.38V13.7c-2.23.48-2.7-.95-2.7-.95-.36-.92-.89-1.16-.89-1.16-.73-.5.06-.49.06-.49.8.06 1.22.83 1.22.83.72 1.22 1.88.87 2.34.66.07-.52.28-.87.51-1.07-1.78-.21-3.65-.89-3.65-3.96 0-.87.31-1.59.83-2.15-.08-.2-.36-1.02.08-2.12 0 0 .68-.22 2.2.82a7.64 7.64 0 0 1 4 0c1.52-1.04 2.2-.82 2.2-.82.44 1.1.16 1.92.08 2.12.52.56.83 1.28.83 2.15 0 3.08-1.87 3.75-3.66 3.95.29.25.55.74.55 1.49v2.36c0 .21.15.45.55.38A8 8 0 0 0 8 0Z"/></svg>GitHub' +
  icon('arrow')
tool('share', tr('复制当前方案链接', 'Copy design link'))
tool('less', tr('缩小', 'Zoom out'))
tool('more', tr('放大', 'Zoom in'))
tool('home', tr('复位视角', 'Reset view'))
tool('full', tr('放大视窗', 'Expand viewer'))
$('custom').innerHTML = icon('sliders') + tr('自定义配色', 'Custom colors') + icon('right')
$('back').innerHTML = icon('left') + tr('主题配色', 'Color themes')
$('restore').innerHTML = icon('home') + tr('恢复主题配色', 'Restore theme')
$('themeTitle').textContent = tr('主题配色', 'Color themes')
$('explodeTitle').textContent = tr('拆解程度', 'Exploded view')
$('distance').setAttribute('aria-label', $('explodeTitle').textContent)
$('all').innerHTML = icon('home') + tr('显示全部零件', 'Show all parts')
$('boardTitle').textContent = tr('电路板', 'Circuit board')
$('copperTitle').textContent = tr('四层走线', 'Copper layers')
const toneRGB = (hex) => hex.match(/../g).map((s) => parseInt(s, 16) / 255)
const smokeBase = { color: '323336', transmission: 23 }
// Lid, base, key, side buttons, base transmission (%) and backdrop.
const themes = [
  ['天空蓝', 'Sky', '83c7fa', '245ca5', 'fffdf7', 'ffc44a', 15, 'd7ecff'],
  ['麻将绿', 'Mahjong', 'faf9f5', '008653', '008653', '008653', 0, 'dfefe5'],
  ['皮卡丘', 'Pikachu', 'faf0e1', smokeBase.color, 'faca32', '333235', smokeBase.transmission, 'f8e9dd'],
  ['樱花', 'Sakura', 'fff4ec', 'e6a1ae', 'f6a9be', 'a64d6c', 0, 'fbe4ea'],
  ['橙棕', 'Saddle', 'ff902d', '703d2f', 'fff0d6', 'eeab60', 0, 'ffe8d4'],
  ['紫晶', 'Amethyst', 'b599d9', '7748a1', 'faf9f5', 'efdcff', 28, 'ebdef8'],
  ['经典蓝', 'Retro', 'fbf6ea', '204881', 'd34735', '163971', 0, 'e0e9f7'],
  ['曜石黄', 'Volt', 'ffd246', '282728', '2d2926', 'ed5742', 0, 'faedc9'],
  ['雪莓', 'Berry', 'fffcf6', 'd1d8de', 'ab2340', 'aab4be', 0, 'f5e5e6'],
  ['烟灰', 'Smoke', '494d54', smokeBase.color, 'fff7e9', 'ff8934', smokeBase.transmission, 'dde0df'],
  ['香芋', 'Lilac', 'fff6e8', '655171', 'b498bb', '70547b', 0, 'efdfeb'],
  ['橘焰', 'Sunset', 'fff8f1', 'cb4332', 'ff8a1b', 'ef573a', 0, 'ffead9'],
]
// Keep theme IDs stable for shared links and thumbnail filenames.
const featured = [2, 3, 9]
const themeOrder = [...featured, ...themes.map((_, i) => i).filter((i) => !featured.includes(i))]
let paint = [],
  theme = themeOrder[0],
  custom = false
const partNames = tr(['上盖', '下壳', '键帽', '侧键'], ['Lid', 'Base', 'Keycap', 'Buttons'])
const finishes = tr(['哑光', '磨砂半透', '透明'], ['Matte', 'Frosted', 'Clear'])
const tiles = options(
  $('swatches'),
  themeOrder.map(
    (i) =>
      '<span class="thumb"><img alt="" src="' +
      asset('p' + i + '.webp') +
      '"><b class="tick">' +
      icon('tick') +
      '</b></span>' +
      themes[i][+english],
  ),
  (position) => choose(themeOrder[position]),
)
tiles.forEach((el) => (el.className = 'tile'))
function choose(i) {
  theme = i
  const t = themes[i]
  paint = t.slice(2, 6).map((h, j) => ({ h, m: j === 1 && t[6] ? 1 : 0, t: (j === 1 && t[6]) || 30 }))
  paint[4] = paint[3]
  custom = false
  document.body.style.setProperty('--wash', '#' + t[7])
  if (failed) $('poster').src = asset('p' + i + '.webp')
  updateColor()
}
function updateColor() {
  const position = themeOrder.indexOf(theme)
  select(tiles, custom ? -1 : position)
  $('count').textContent = custom
    ? tr('自定义', 'Custom')
    : String(position + 1).padStart(2, '0') + ' / ' + themes.length
  invalidate()
}
function edit(on) {
  $('editor').hidden = !on
  $('themes').hidden = on
  if (!on) return
  $('parts').replaceChildren()
  partNames.forEach((name, i) => {
    const row = document.createElement('div'),
      q = paint[i]
    row.className = 'field'
    row.innerHTML =
      '<input aria-label="' +
      name +
      '" type="color" value="#' +
      q.h +
      '"><span>' +
      name +
      '</span><select aria-label="' +
      name +
      ' ' +
      tr('材质', 'finish') +
      '">' +
      finishes.map((s) => '<option>' + s + '</option>').join('') +
      '</select>'
    const sel = row.querySelector('select'),
      picker = row.querySelector('input')
    sel.selectedIndex = q.m
    picker.oninput = sel.onchange = () => {
      q.h = picker.value.slice(1)
      q.m = sel.selectedIndex
      custom = true
      updateColor()
    }
    $('parts').append(row)
  })
}
$('custom').onclick = () => edit(true)
$('back').onclick = () => edit(false)
$('restore').onclick = () => {
  choose(theme)
  edit(true)
}
const labels = tr(['整机', '拆解', 'PCB', '走线'], ['Device', 'Explode', 'PCB', 'Layers'])
const tabs = options(
  document.querySelector('nav'),
  labels.map((s, i) => icon(['box', 'stack', 'chip', 'route'][i]) + s),
  (i) => {
    const animate = i === 1 && mode === 0 && draw && !noMotion.matches
    show(i)
    if (animate) unfold()
  },
)
const names = tr(
  [
    '上盖、挂钩与弹扣',
    '主键帽',
    '侧键',
    '进声围框与导光件',
    '电池、马达与出线板',
    '内部螺丝 × 2',
    '机械轴',
    'PCB 与元件',
    '下壳',
  ],
  [
    'Lid, hooks & clips',
    'Keycap',
    'Buttons',
    'Light guide & mic ports',
    'Battery & motor',
    'Two internal screws',
    'Key switch',
    'PCB assembly',
    'Base',
  ],
)
const checks = names.map((name, i) => {
  const label = document.createElement('label')
  label.innerHTML = '<input type="checkbox" checked>' + name
  $('groups').append(label)
  const box = label.firstChild
  box.onchange = () => {
    vis[i + 1] = box.checked
    invalidate()
  }
  return box
})
$('all').onclick = () => {
  vis.fill(true)
  checks.forEach((c) => (c.checked = true))
  invalidate()
}
// Detail views leave the user's exploded distance and layer selection intact.
let detail = 0
const detailGroups = [
  null,
  Array.from({ length: 10 }, (_, i) => [3, 6, 7, 8, 9].includes(i)),
  Array(10).fill(true),
  Array.from({ length: 10 }, (_, i) => i === 3 || i === 8),
  Array.from({ length: 10 }, (_, i) => i === 1 || i === 5),
  Array.from({ length: 10 }, (_, i) => i === 1),
  Array.from({ length: 10 }, (_, i) => i !== 1),
  Array(10).fill(true),
]
const details = options(
  $('details'),
  tr(
    ['零件分解', '内部螺丝', '按压位置', '右侧键', '双托板', '上盖内侧', '横放电池', '左侧键'],
    ['Parts', 'Screws', 'Release', 'SW4', 'Motor', 'Lid', 'Battery', 'Slider'],
  ),
  (i) => {
    setDetail(i)
    reset()
  },
)
const travel = $('travel')
const housing = $('housing')
const projection = $('projection')
$('keyHeightLabel').textContent = tr('外凸', 'Height')
projection.add(new Option('1.2 mm', '12'))
projection.add(new Option(tr('1.0 mm 对比', '1.0 mm test'), '10'))
projection.value = params.get('height') === '10' ? '10' : '12'
projection.onchange = () => {
  if (!housing.checked) housing.checked = true
  if (!profile) reset()
  profile = true
  mat = orient(detail === 3 ? 90 : -90, 65)
  focus = [detail === 3 ? 16 : -16, 11, -3.6]
  invalidate()
}
let profile = false
const isButton = () => detail === 3 || detail === 7
$('housingLabel').textContent = tr('显示外壳', 'Show housing')
housing.onchange = () => reset()
function strokeInfo() {
  const mm = (n) => (n / 100).toFixed(2) + ' mm'
  const t = +travel.value
  const free = 10
  $('ribSection').hidden = detail !== 3
  if (detail === 3) {
    $('ribLabel').textContent = tr('挡筋与挡翼间隙', 'Stop clearance')
    $('ribGap').textContent = mm(45 - t)
    $('cancelFlange').setAttribute('y', (1.85 - t / 100).toFixed(2))
  }
  $('pushValue').textContent = mm(t)
  $('gap').textContent = tr('剩余空程 ', 'Gap ') + mm(Math.max(0, free - t))
  $('act').textContent =
    (detail === 7 ? tr('拨杆行程 ', 'Lever ') : tr('推头行程 ', 'Plunger ')) + mm(Math.max(0, t - free))
}
travel.oninput = () => {
  strokeInfo()
  invalidate()
}
function setDetail(i) {
  detail = i
  $('studio').classList.toggle('closeup', i >= 3)
  select(details, i)
  $('assemblyControls').hidden = i !== 0
  $('detailInfo').hidden = i === 0
  $('stroke').hidden = !isButton()
  if (!i) return
  if (isButton()) {
    travel.max = i === 7 ? 160 : 30
    travel.value = 0
    travel.dir = i === 7 ? 'rtl' : 'ltr'
    $('pushLabel').textContent = i === 7 ? tr('拨动距离', 'Slider travel') : tr('按压距离', 'Button travel')
    strokeInfo()
  }
  if (i >= 4) {
    const [title, text, note] = [
      [
        tr('马达双托板', 'Motor supports'),
        tr('两块蓝色托板与上盖一体成型。马达粘在上盖内顶，出线板朝内顶。', 'The two blue supports are integral to the lid. The motor adheres to the inside of the lid with its terminal board facing the adhesive side.'),
        tr('蓝色仅标示托板位置，实际与上盖同色。已隐藏电池和引线。', 'The supports print in the lid color. Battery and leads hidden for clarity.'),
      ],
      [
        tr('上盖内侧', 'Inside the lid'),
        tr('左侧旧线槽已填平，四个定位耳各预压 0.04 mm。先挂住麦克风端，再压合 USB-C 端。', 'The left wire recess is filled. Each of the four tabs has 0.04 mm of nominal interference. Hook the mic end first, then press down the USB-C end.'),
        tr('蓝色标出取消键的两条挡筋。与挡翼的间隙从静止时的 0.45 mm 减至直按到底的 0.15 mm。', 'Blue marks both stops for the cancel button. The gap to the flange goes from 0.45 mm at rest to 0.15 mm at full travel.'),
      ],
      [
        tr('横放电池', 'Battery placement'),
        tr('电池尺寸为 23 × 19.5 × 6 mm。长边横跨机身，短边沿主键到 USB-C 的方向。', 'The 23 × 19.5 × 6 mm battery spans the case width. Its short side runs from the key toward USB-C.'),
        tr('已隐藏上盖。电池按 0.20 mm 双面胶贴在上盖内侧，引线走向仅供参考。', 'Lid hidden. The battery attaches to the lid with 0.20 mm tape. Lead routing is illustrative.'),
      ],
      [
        tr('左侧电源拨钮', 'Power slider'),
        tr('向左拖动滑块，拨钮先走 0.10 mm 空程，随后拨叉带动开关拨杆移动 1.50 mm。', 'Drag left to take up 0.10 mm of play, then move the switch lever by 1.50 mm.'),
        tr('靠 USB-C 的旧线槽已填平，拨钮行程不变。隐藏外壳可看拨叉。打印版外凸 1.2 mm。', 'Filling the recess toward USB-C leaves slider travel unchanged. Hide the housing to see the fork. The print projects 1.2 mm.'),
      ],
    ][i - 4]
    $('detailTitle').textContent = title
    $('detailText').textContent = text
    $('detailNote').textContent = note
    return
  }
  if (i === 3) {
    $('detailTitle').textContent = tr('右侧取消键 · SW4', 'Cancel button · SW4')
    $('detailText').textContent = tr(
      '拖动滑块，观察按键向壳内移动。前 0.10 mm 为空程，随后推头向内移动 0.20 mm。',
      'Drag to close the 0.10 mm gap, then move the white plunger through its 0.20 mm stroke.',
    )
    $('detailNote').textContent = tr(
      '蓝色是上盖挡筋，橙色是取消键挡翼。打印版外凸 1.2 mm。',
      'Blue shows the lid stops, orange the button flange. The print projects 1.2 mm.',
    )
    return
  }
  const screws = i === 1
  $('detailTitle').textContent = screws
    ? tr('PCB 内部固定', 'Board mounting')
    : tr('USB-C 端双点按压', 'USB-C release points')
  $('detailText').textContent = screws
    ? tr(
        '金色标出两颗 M2×3 低头螺丝。它们穿过 R11 电路板原有的两个安装孔，从上方锁入下壳。',
        'Two M2×3 low-profile screws, highlighted in gold, pass through the existing R11 mounting holes into the base.',
      )
    : tr(
        '同时向内按两处橙色区域，先抬起 USB-C 端。再把上盖往 USB-C 方向轻带，让麦克风端的两个挂钩退出。',
        'Press both orange areas inward and lift the USB-C end first. Slide the lid toward USB-C to free the two hooks at the mic end.',
      )
  $('detailNote').textContent = screws
    ? tr(
        '上盖由两个挂钩和两个弹扣固定。底部没有外露螺丝。',
        'Two hooks and two clips secure the lid. No screws are exposed underneath.',
      )
    : tr(
        '橙色仅标示试按位置。拆盖时托住上盖，给马达和电池引线留出余量。实际松紧需试装确认。',
        'Orange marks indicate where to press. Support the lid and leave slack in the motor and battery leads. Verify retention on a prototype.',
      )
}
let unfolding
function unfold() {
  const start = performance.now()
  const frame = (now) => {
    const t = clamp((now - start) / 740, 0, 1)
    const blend = t * t * (3 - 2 * t)
    mat = orient(61 - 13 * blend, 48 - 32 * blend)
    setSpread(Math.round(blend * 100))
    invalidate()
    if (t < 1) unfolding = requestAnimationFrame(frame)
  }
  frame(start)
}
$('distance').oninput = () => {
  cancelAnimationFrame(unfolding)
  setSpread(+$('distance').value)
  invalidate()
}
function setSpread(val) {
  spread = val / 100
  $('distance').value = val
  $('amount').textContent = val + '%'
}
const sides = options($('sides'), tr(['顶面', '底面'], ['Top', 'Bottom']), (i) => {
  side = i
  reset()
})
const boardInfo = [
  tr(
    '顶面有 USB-C、RGB 灯和右侧麦克风。左侧麦克风与去耦电容预留焊盘。',
    'USB-C, the RGB LED and right microphone are fitted. Pads for the left microphone and its capacitor are reserved.',
  ),
  tr(
    '四个调试点与热插拔轴座焊盘对齐。IMU、RGB 下移，右侧为 KEY 与 DBG。左下角留出天线净空。',
    'Four debug pads align with the hot-swap socket. IMU and RGB sit lower, with KEY and DBG on the right. The lower left is reserved for the antenna.',
  ),
]
$('spec').innerHTML = [
  [tr('主控', 'MCU'), 'SF32LB525UC6'],
  ['Flash', '8 MiB'],
  ['SW4', 'SKRTLAE010'],
  [tr('板框', 'Outline'), '28 × 50 mm'],
  [tr('板厚', 'Thickness'), '1.6 mm'],
  [tr('叠层', 'Stackup'), tr('四层 · 3313', '4 layers · 3313')],
]
  .map(([k, v]) => '<div><dt>' + k + '</dt><dd>' + v + '</dd></div>')
  .join('')
const layers = options(
  $('stack'),
  tr(
    ['顶层信号', '电源与信号', '主地平面', '底层信号'],
    ['Top signals', 'Power & signals', 'Ground plane', 'Bottom signals'],
  ).map((s, i) => '<strong>L' + (i + 1) + '</strong>' + s + icon('tick')),
  setLayer,
)
const copper = $('copper')
copper.onload = invalidate
function setLayer(i) {
  layer = i
  select(layers, i)
  copper.src = asset('l' + (i + 1) + '.webp')
  copper.alt = layers[i].textContent
  $('layerInfo').textContent = tr(
    revision + ' Gerber 顶视图，USB-C 朝下。切换图层时保留缩放位置，方便对照走线。',
    revision + ' Gerber viewed from above, USB-C down. Pan and zoom stay in place when switching layers.',
  )
  invalidate()
}

let mode = 0,
  side = 1,
  layer = 0,
  spread = 0,
  vis = [],
  mat,
  focus,
  pan,
  zoom
let pending = false,
  draw,
  spinning = false,
  turn = null,
  lastFrame = 0,
  failed = false
const noMotion = matchMedia('(prefers-reduced-motion: reduce)')
const clamp = (n, min, max) => Math.min(max, Math.max(min, n))
function orient(az, el) {
  const a = (az * Math.PI) / 180,
    b = (el * Math.PI) / 180
  const c = Math.cos(a),
    s = Math.sin(a),
    u = Math.sin(b),
    v = Math.cos(b)
  return [c, -s * u, s * v, s, c * u, -c * v, 0, v, u]
}
// Orbit the long axis. The changing pitch reveals both ends and levels out
// when each side button faces the camera.
function turntable(a) {
  const c = Math.cos(a), s = Math.sin(a)
  const pitch = -0.54 * c
  const u = Math.sin(pitch), v = Math.cos(pitch)
  return [c, -s * u, s * v, 0, v, u, -s, -c * u, c * v]
}
const angles = {
  '': [tr('视角', 'View'), 61, 48],
  front: [tr('正面', 'Front'), 0, 90],
  right: [tr('右侧', 'Right'), 90, 0],
  rear: [tr('背面', 'Back'), 180, -90],
  left: [tr('左侧', 'Left'), -90, 0],
  usb: ['USB-C', 0, 0],
  mic: [tr('麦克风', 'Mic'), 180, 0],
}
const angle = $('angle')
angle.setAttribute('aria-label', tr('选择整机视角', 'Device view'))
for (const [value, [name]] of Object.entries(angles)) angle.add(new Option(name, value))
function lookAt(value) {
  if (!Object.hasOwn(angles, value)) return
  reset()
  angle.value = value
  const [, az, el] = angles[value]
  mat = orient(az, el)
}
angle.onchange = () => lookAt(angle.value)
function rotate(dx, dy) {
  profile = false
  turn = null
  angle.value = ''
  const co = Math.cos(dx),
    si = Math.sin(dx),
    c = Math.cos(dy),
    s = Math.sin(dy)
  for (let j = 0; j < 9; j += 3) {
    const x = co * mat[j] + si * mat[j + 2],
      z = -si * mat[j] + co * mat[j + 2],
      y = c * mat[j + 1] - s * z
    mat[j + 2] = s * mat[j + 1] + c * z
    mat[j] = x
    mat[j + 1] = y
  }
  invalidate()
}
function pixels(w, h) {
  if (detail === 4) return Math.min(w / 43, h / 44) * zoom
  if (detail === 5 || detail === 6) return Math.min(w / 47, h / 80) * zoom
  if (isButton()) return (housing.checked ? Math.min(w / 28, h / 36) : Math.min(w / 15, h / 20)) * zoom
  if (detail === 1) return Math.min(w / 58, h / 94) * zoom
  if (detail === 2) return Math.min(w / 43, h / 49) * zoom
  const fit =
    mode === 1
      ? Math.min(w / 68, h / (85 + spread * 60))
      : mode === 2
        ? Math.min(w / 39, h / 55)
        : Math.min(w / 69, h / 93)
  return fit * zoom
}
function shadow() {
  $('studio').classList.toggle('zoomed', zoom > 1.1)
  const el = $('shadow')
  el.hidden = mode !== 0 || failed || !draw
  if (el.hidden) return
  const w = scene.clientWidth,
    h = scene.clientHeight,
    s = pixels(w, h)
  const [a, b, , c, d, , x, y, z] = mat
  const width = s * 32,
    length = s * 53
  const offset = -Math.max(0, Math.min(1, z * 5)) * 10.25 * s
  el.style.opacity = clamp((Math.abs(z) - 0.12) * 3.6, 0, 1) * (z < 0 ? 0.48 : 1)
  el.style.setProperty('--blur', s * (z < 0 ? 1.5 : 0.84) + 'px')
  for (const [i, node] of Array.from(el.children).entries()) {
    node.style.width = width + 'px'
    node.style.height = length + 'px'
    node.style.borderRadius = s * 8 + 'px'
    const dx = (pan[0] * w) / 2 + x * offset + s * (i ? 2 : 0.6),
      dy = (-pan[1] * h) / 2 - y * offset + s * (i ? 2 : 0)
    node.style.transform = 'translate(-50%,-50%) matrix(' + [a, -b, -c, d, dx, dy].join(',') + ')'
  }
}
function invalidate() {
  if (pending) return
  pending = true
  requestAnimationFrame((t) => {
    pending = false
    if (spinning && draw) {
      const step = Math.max(0, Math.min(100, t - lastFrame)) * (2 * Math.PI / 14000)
      if (mode === 0) {
        turn = (turn + step) % (2 * Math.PI)
        mat = turntable(turn)
        invalidate()
      } else rotate(step, 0)
      lastFrame = t
    }
    $('ratio').value = Math.round(zoom * 100) + '%'
    shadow()
    if (mode === 3) {
      constrainPan()
      copper.style.transform =
        'translate(' +
        (pan[0] * scene.clientWidth) / 2 +
        'px,' +
        (-pan[1] * scene.clientHeight) / 2 +
        'px) scale(' +
        zoom +
        ')'
    } else if (draw) draw()
  })
}
function spin(on) {
  cancelAnimationFrame(unfolding)
  spinning = on
  if (on) {
    angle.value = ''
    if (mode === 0 && turn === null) turn = 0.54
  }
  $('spin').setAttribute('aria-pressed', on)
  tool('spin', on ? tr('暂停旋转', 'Pause rotation') : tr('360° 自动旋转', 'Rotate 360°'), on ? 'pause' : 'spin')
  $('spin').append('360°')
  lastFrame = performance.now()
  invalidate()
}
function reset() {
  profile = false
  spin(false)
  angle.value = ''
  turn = null
  zoom = 1
  pan = [0, 0]
  focus = [0, 0, 0.38]
  mat = orient(61, 48)
  if (mode === 1) mat = orient(48, 16)
  if (isButton()) {
    const sign = detail === 3 ? 1 : -1
    mat = housing.checked ? orient(sign * 90, detail === 3 ? 10 : 0) : orient(-sign * 6, 66)
    focus = housing.checked ? [sign * 12.5, 11, -1.45] : [sign * 13.25, 11, -4.05]
  } else if (detail === 1) {
    mat = orient(23, 74)
    focus = [0, 0, -4]
  } else if (detail === 2) {
    mat = orient(0, 0)
    focus = [0, 0, 0]
  } else if (detail === 4) {
    mat = orient(-8, -74)
    focus = [0, -21, 0]
  } else if (detail === 5) {
    mat = orient(0, -75)
  } else if (detail === 6) {
    mat = orient(0, 90)
  }
  if (mode === 2) {
    focus = [0, 0, -6.53]
    mat = side ? orient(180, -90) : orient(0, 90)
    $('sideInfo').textContent = boardInfo[side]
    select(sides, side)
  }
}
function show(i) {
  mode = i
  setDetail(0)
  document.body.dataset.mode = i
  select(tabs, i)
  edit(false)
  ;['themes', 'explode', 'board', 'layers'].forEach((id, j) => ($(id).hidden = i !== j))
  scene.setAttribute('aria-label', labels[i])
  $('tip').textContent =
    i === 3
      ? tr('拖动平移  ·  滚轮缩放', 'Drag to pan  ·  Scroll to zoom')
      : tr(
          '拖动旋转  ·  滚轮缩放  ·  双击复位',
          'Drag to rotate  ·  Scroll to zoom  ·  Double-click to reset',
        )
  cv.hidden = i === 3 || failed
  $('poster').hidden = !failed || i === 3
  $('loading').hidden = !!draw || i === 3
  $('studio').classList.toggle('fallback', failed && i !== 3)
  $('spin').hidden = i === 3
  angle.hidden = i !== 0
  copper.hidden = i !== 3
  if (i === 3) setLayer(layer)
  else if (!draw && !failed) loadModel()
  vis = Array(10).fill(true)
  checks.forEach((c) => (c.checked = true))
  if (i === 2) {
    vis.fill(false)
    vis[8] = true
  }
  setSpread(i === 1 ? 100 : 0)
  reset()
}
function zoomBy(factor, x = 0, y = 0) {
  cancelAnimationFrame(unfolding)
  const newZoom = clamp(zoom * factor, 0.6, mode === 3 ? 7 : 4)
  pan = pan.map((p, i) => p + (p - [x, y][i]) * (newZoom / zoom - 1))
  zoom = newZoom
  constrainPan()
  invalidate()
}
function constrainPan() {
  pan = pan.map((v, i) => {
    const fraction = i ? copper.offsetHeight / scene.clientHeight : copper.offsetWidth / scene.clientWidth
    const limit = mode === 3 ? Math.max(0, zoom * fraction - 0.93) : Math.max(0.75, zoom)
    return clamp(v, -limit, limit)
  })
}
function focusAt(factor, x, y) {
  const r = scene.getBoundingClientRect()
  zoomBy(factor, ((x - r.left) / r.width) * 2 - 1, 1 - ((y - r.top) / r.height) * 2)
}
function shift(dx, dy) {
  pan[0] += (dx * 2) / scene.clientWidth
  pan[1] -= (dy * 2) / scene.clientHeight
  constrainPan()
  invalidate()
}
const points = new Map()
function gesture() {
  const [[a, b], [c, d]] = points.values()
  return [(a + c) / 2, (b + d) / 2, Math.max(2, Math.hypot(c - a, d - b))]
}
scene.onpointerdown = (e) => {
  spin(false)
  scene.setPointerCapture(e.pointerId)
  points.set(e.pointerId, [e.clientX, e.clientY])
}
scene.onpointermove = (e) => {
  if (!points.has(e.pointerId)) return
  const [x, y] = points.get(e.pointerId),
    multi = points.size > 1
  const before = multi && gesture()
  points.set(e.pointerId, [e.clientX, e.clientY])
  if (multi) {
    const [a, b, d] = gesture()
    focusAt(d / before[2], a, b)
    shift(a - before[0], b - before[1])
  } else if (mode === 3 || e.buttons === 2 || e.shiftKey) shift(e.clientX - x, e.clientY - y)
  else rotate((e.clientX - x) * 0.009, (e.clientY - y) * 0.009)
}
scene.onpointercancel = scene.onlostpointercapture = scene.onpointerup = (e) => points.delete(e.pointerId)
scene.oncontextmenu = (e) => e.preventDefault()
scene.addEventListener(
  'wheel',
  (e) => {
    e.preventDefault()
    focusAt(Math.exp(-e.deltaY * (e.ctrlKey ? 0.012 : 0.0016)), e.clientX, e.clientY)
  },
  { passive: false },
)
scene.ondblclick = reset
scene.onkeydown = (e) => {
  const move = { ArrowLeft: [-1, 0], ArrowRight: [1, 0], ArrowUp: [0, -1], ArrowDown: [0, 1] }[e.key]
  if (!move) return
  e.preventDefault()
  const [x, y] = move
  if (mode === 3) shift(x * 30, y * 30)
  else {
    spin(false)
    rotate(x * 0.2, y * 0.2)
  }
}
$('spin').onclick = () => spin(!spinning)
$('home').onclick = reset
$('less').onclick = () => zoomBy(1 / 1.25)
$('more').onclick = () => zoomBy(1.25)
$('full').onclick = () => {
  const full = document.body.classList.toggle('focus')
  tool('full', full ? tr('退出大图', 'Exit') : tr('放大视窗', 'Expand viewer'), full ? 'close' : 'full')
  document.querySelector('header').inert = full
  document.querySelector('aside').inert = full
}
document.addEventListener('keydown', (e) => {
  if (e.key === 'Escape' && document.body.classList.contains('focus')) $('full').click()
})
new ResizeObserver(invalidate).observe(scene)

let timer
$('share').onclick = async () => {
  const url = new URL(location.href)
  url.search = ''
  const q = url.searchParams
  if (english) q.set('lang', 'en')
  q.set('theme', theme)
  if (custom)
    q.set(
      'paint',
      paint
        .slice(0, 4)
        .map((p) => p.h + p.m)
        .join(''),
    )
  q.set('view', mode)
  if (mode !== 3) q.set('spin', Number(spinning))
  if (mode === 0 && angle.value) q.set('angle', angle.value)
  if (mode === 1) {
    if (detail) q.set('detail', detail)
    if (isButton()) {
      q.set('travel', travel.value)
      q.set('height', projection.value)
      if (profile) q.set('profile', 1)
      q.set('shell', Number(housing.checked))
    }
    q.set('spread', $('distance').value)
    q.set('visible', vis.slice(1).map(Number).join(''))
  }
  if (mode === 2) q.set('side', side)
  if (mode === 3) q.set('layer', layer)
  try {
    await navigator.clipboard.writeText(url.href)
    $('toast').textContent = tr('方案链接已复制', 'Design link copied')
    $('toast').hidden = false
    clearTimeout(timer)
    timer = setTimeout(() => ($('toast').hidden = true), 2000)
  } catch {
    prompt(tr('复制方案链接', 'Copy design link'), url.href)
  }
}
let loading = false
function loadModel() {
  if (loading) return
  loading = true
  const script = document.createElement('script')
  script.src = asset('assembly.js')
  script.onerror = fallback
  script.onload = async () => {
    try {
      draw = await openModel(asset)
      $('loading').hidden = true
      invalidate()
    } catch (e) {
      console.warn(e)
      fallback()
    }
  }
  document.head.append(script)
}
function fallback() {
  failed = true
  draw = null
  $('poster').src = asset('p' + theme + '.webp')
  $('custom').hidden = true
  spin(false)
  tabs[1].disabled = tabs[2].disabled = true
  $('loading').textContent = tr(
    '3D 加载失败，可查看配色和走线',
    '3D unavailable. Colors and layers are available.',
  )
  if (mode !== 3) show(0)
}
cv.addEventListener('webglcontextlost', (e) => {
  e.preventDefault()
  fallback()
})
cv.addEventListener('webglcontextrestored', () => location.reload())
function read(key, max, def = 0) {
  const n = Number(params.get(key) ?? def)
  return Number.isInteger(n) && n >= 0 && n <= max ? n : def
}
choose(read('theme', themes.length - 1, themeOrder[0]))
const code = params.get('paint')
if (/^(?:[\da-f]{6}[012]){4}$/i.test(code)) {
  code.match(/.{7}/g).forEach((s, i) => {
    paint[i].h = s.slice(0, 6)
    paint[i].m = +s[6]
  })
  custom = true
  updateColor()
}
side = read('side', 1, 1)
layer = read('layer', 3)
show(read('view', 3))
if (mode === 1) {
  setSpread(read('spread', 100, 100))
  setDetail(read('detail', details.length - 1))
  if (isButton()) {
    housing.checked = !!read('shell', 1, 1)
    travel.value = read('travel', +travel.max)
    strokeInfo()
  }
  reset()
  if (isButton() && housing.checked && params.get('profile') === '1') projection.onchange()
  const mask = params.get('visible')
  if (/^[01]{9}$/.test(mask)) checks.forEach((c, i) => (c.checked = vis[i + 1] = mask[i] === '1'))
}
if (mode === 0 && params.has('angle')) lookAt(params.get('angle'))
else if (mode !== 3 && read('spin', 1, mode === 0 && !noMotion.matches ? 1 : 0)) spin(true)
