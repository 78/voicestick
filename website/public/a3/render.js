async function openModel(asset) {
  const gl = cv.getContext('webgl2', { antialias: true, alpha: true, powerPreference: 'default' })
  if (!gl) throw Error('WebGL 2')
  const { count, b } = data
  // The six attribute streams are delta-coded. Positions use micrometres,
  // normals signed bytes. Triangle indices follow as zigzag varints.
  // Fetch textures alongside the mesh while the geometry is being decoded.
  const textures = ['rear.png', 'front.png'].map((file) => {
    const image = new Image()
    image.src = asset(file)
    return image
  })
  const mesh = await fetch(asset('mesh.bin'))
  if (!mesh.ok) throw Error('Mesh HTTP ' + mesh.status)
  const bytes = new Uint8Array(
    await new Response(mesh.body.pipeThrough(new DecompressionStream('deflate'))).arrayBuffer(),
  )
  const vertices = new Int16Array(count * 6)
  for (let j = 0; j < 6; j++) {
    let value = 0
    for (let i = 0; i < count; i++) {
      value += bytes[count * j + i]
      if (j < 3) value += bytes[count * (6 + j) + i] << 8
      vertices[6 * i + j] = j < 3 ? value : ((value << 24) >> 24) * 258
    }
  }
  const indices = new Uint32Array(b.reduce((n, item) => n + item[1], 0))
  let at = 9 * count,
    last = 0
  for (let i = 0; i < indices.length; i++) {
    let value = 0,
      shift = 0,
      byte
    do {
      byte = bytes[at++]
      value |= (byte & 127) << shift
      shift += 7
    } while (byte & 128)
    last += (value >>> 1) ^ -(value & 1)
    indices[i] = last
  }
  const prog = gl.createProgram()
  function shader(type, source) {
    const obj = gl.createShader(type)
    gl.shaderSource(obj, source)
    gl.compileShader(obj)
    if (!gl.getShaderParameter(obj, gl.COMPILE_STATUS)) throw Error(gl.getShaderInfoLog(obj))
    gl.attachShader(prog, obj)
  }
  shader(
    gl.VERTEX_SHADER,
    `#version 300 es
 layout(location=0) in vec3 xyz;layout(location=1) in vec3 nor;
 uniform mat3 basis;uniform vec2 scale,pan;uniform vec3 focus,delta;uniform float insetX;
 out vec3 n0;out vec3 p;
 void main(){vec3 v=xyz*.001;
 // Only the exposed ends of the solid pads move in the 1.0 mm study.
 // Keep the push land, fork and switch datums fixed.
 if(abs(v.x)>16.) v.x+=insetX;
 p=v+vec3(17.,-27.,5.735);vec3 c=basis*(v+delta-focus);n0=basis*nor;gl_Position=vec4(c.xy*scale+pan,-c.z*.008,1.);}`,
  )
  shader(
    gl.FRAGMENT_SHADER,
    `#version 300 es
 precision highp float;
 uniform mat3 basis;uniform vec3 color;uniform int id;uniform sampler2D rear,front,scene;
 uniform int medium,detail; uniform float trans,assembled;uniform vec2 px;
 in vec3 n0;in vec3 p;out vec4 outColor;
 float sat(float x){return clamp(x,0.,1.);}
 float box(vec2 p,vec2 h,float r){vec2 q=abs(p)-h+r;return min(max(q.x,q.y),0.)+length(max(q,0.))-r;}
 float glow(vec3 v,vec3 l,float s){return pow(max(dot(v,normalize(l)),0.),s);}
 vec3 behind(vec2 uv){vec4 v=texture(scene,uv);return v.rgb+vec3(.53,.56,.54)*(1.-v.a);}
 void main(){
 vec3 n=normalize(n0);
 // Exact normal of the shallow keycap dish z=17.46-0.22*(1-(r/8)^2)^3.
 if(id==2&&p.z>17.23){vec2 q=p.xy-vec2(17.,-15.44);float u=1.-dot(q,q)/64.;
 if(u>0.)n=basis*normalize(vec3(-.020625*u*u*q,1.));}
 if(n.z<0.)n=-n;
 vec3 c=color;
 vec3 r=reflect(vec3(0,0,-1),n);
 float lam=.67+.235*dot(n,normalize(vec3(-.44,.77,.72)))+.055*n.z+.066*n.y;
 lam+=.035*dot(n,normalize(vec3(.8,.7,.4)));
 lam+=.026*sat(.5-(p.y+p.x*.5)/53.);
 if(id<=4){
   // Broad falloff over the face and a soft reflection on the moulded edges.
   lam+=.039*cos((p.x+p.y*.4)*.098+.25);
   lam-=.065*sat((7.-p.z)/10.);
 }
 float edge=pow(max(0.,1.-n.z),3.);
 float fine=glow(r,vec3(-.58,.65,.66),30.)+.65*glow(r,vec3(.78,-.35,.4),42.);
 float soft=glow(r,vec3(.65,.85,1.),4.);
 float stripLight=glow(r,vec3(-.61,.68,-.28),10.)+.7*glow(r,vec3(.79,.45,-.53),9.);
 float spec=.31*fine+.066*soft+.21*edge+.255*stripLight;
 if(id<=4){
   spec+=.135*glow(r,vec3(-.85,-.1,-.54),16.);
   spec+=.05*glow(r,vec3(.9,.6,.27),5.);
 }
 float grain=fract(52.982*fract(dot(gl_FragCoord.xy,vec2(.06711056,.00583715))))-.5;
 if(id==10){
  if(p.z< -1.58||p.z>-.02){
   vec2 uv=vec2(1.-(p.x-3.)/28.,(-p.y-2.)/50.);
   vec3 t=p.z<-.8?texture(rear,uv).rgb:texture(front,uv).rgb;
   vec3 finish=p.y>-15.||p.x<7.||p.x>28.?vec3(.88,.68,.32):vec3(.8,.81,.82);
   c=mix(mix(c+.071*t.r,finish,t.g),vec3(.91,.92,.92),t.b);spec*=.37;
  }else{c=vec3(.12,.125,.12);}
 }
 if(id==29)c=vec3(.34,.38,.43);
 if(id==34&&p.x<8.3)c=vec3(.93,.64,.13);
 if(id==5){c=vec3(1.,.86,.31);lam=1.;spec+=.075;}
 if(id==0){
  // The closed lid has a pair of stops behind the cancel button.
  // Tint their interior surfaces only in the dedicated lid view.
  if(detail==5 && p.x>=29.479 && p.x<31.799 && p.z>=4.299 && p.z<=7.281 &&
    (abs(p.y+11.32)<=.801 || abs(p.y+20.68)<=.801)){
     c=vec3(.10,.52,.81);lam+=.075;
  }
  // Highlight only the two integral supports in the motor view.
  float edgeX=min(p.x,34.-p.x);
  if(detail==4 && p.y<=-46.899 && p.y>=-50.601 && p.z>=5.549 && p.z<=7.671 && edgeX<9.201 && edgeX>=2.19 &&
    (edgeX>2.22+max(0.,5.2-sqrt(max(0.,27.04-pow(max(0.,-47.6-p.y),2.))))||p.z<6.079)){
     c=vec3(.10,.52,.81);lam+=.075;
  }
  lam+=.026*soft+.03*n.x-.012;
  float d=box(p.xy-vec2(17.,-15.44),vec2(10.27,9.27),2.18);
  if(p.z>10.9)lam*=1.-.33*exp(-max(0.,d)*.97)*assembled;
  lam*=1.-.14*exp(-abs(p.z-6.08)*16.);
  spec*=.84;
 }
 if(id==2){
  lam+=.03*n.y-.04*n.x;
  vec2 socket=abs(p.xy-vec2(17.,-16.));
  if(p.z>11.701&&p.z<15.01&&socket.x<=2.50&&socket.y<=3.23){
    float occ=sat((p.z-11.70)/2.);
    lam*=1.-.61*occ;spec*=1.-.81*occ;
  }
  if(p.z>17.15){
  float strip=glow(r,vec3(-.08,.067,1.),178.)+glow(r,vec3(-.598,.307,.745),145.);
  spec+=.10*strip;
  lam-=.066;
  float dish=sat(1.-distance(p.xy,vec2(17.,-15.44))/8.);
  lam-=.044*dish;
  }
  lam*=1.-.21*sat((15.-p.z)*.4)*assembled;spec*=.69;
 }
 if(id==3||id==4){spec*=.64;lam+=.065;}
 if(id==41) {
  c=detail==1?vec3(1.,.63,.15):vec3(.53,.56,.60);
  spec+=.18*fine;
 }
 // Press patches are annotations on the USB wall, not changes to the shell.
 if(detail==2&&id==0&&p.y< -53.99){
  float d=box(vec2(abs(p.x-17.)-6.68,p.z-7.55),vec2(2.50,1.47),.65);
  if(d<0.){
   outColor=vec4(mix(vec3(1.,.41,.035),vec3(1.),smoothstep(-.14,-.06,d)),1.);
   return;
  }
 }
 if(medium==2){
  vec4 src=texture(scene,gl_FragCoord.xy*px);
  vec3 b=src.rgb+vec3(.90,.92,.94)*(1.-src.a);
  outColor=vec4(mix(b*(.82+.18*color),color*lam,.05+.46*edge)+spec*.90+.14*edge,1.);return;
 }
 if(medium==1){
  vec2 uv=gl_FragCoord.xy*px;
  vec2 d=px*clamp(.0040/px.y,1.,6.);
  vec3 b=behind(uv)*.24;
  for(int i=0;i<8;i++){
   float a=float(i)*.785398+0.145;
   b+=.095*behind(uv+vec2(cos(a),sin(a))*d);
  }
  float h=min(distance(p.xy,vec2(27.2,-5.8)),distance(p.xy,vec2(6.8,-48.2)));
  float dark=1.-smoothstep(2.8,3.5,h);
  float f=trans*(1.-.66*edge)*(1.-(id==1?.38*dark:0.));
  c=mix(max(color-.022,vec3(0.))*lam,b,f)+vec3(.022,.024,.027)+spec*.86+.031*edge;
  c+=.023*exp(-pow(abs(p.x+p.y*.38-4.)/7.,2.))+.022*grain;
  if(id<=1)  c*=1.-.18*exp(-abs(p.z-6.08)*14.);
  outColor=vec4(c,1.);return;
 }
 if(id>90)spec*=.47;
 outColor=vec4(c*lam+spec+.022*grain,1.);
 }`,
  )
  gl.linkProgram(prog)
  if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) throw Error(gl.getProgramInfoLog(prog))
  gl.useProgram(prog)
  const loc = {}
  for (const s of 'medium detail basis scale pan focus delta insetX color id trans assembled rear front scene px'.split(
    ' ',
  ))
    loc[s] = gl.getUniformLocation(prog, s)
  for (const [target, buf] of [
    [gl.ARRAY_BUFFER, vertices],
    [gl.ELEMENT_ARRAY_BUFFER, indices],
  ]) {
    gl.bindBuffer(target, gl.createBuffer())
    gl.bufferData(target, buf, gl.STATIC_DRAW)
  }
  for (let i = 0; i < 2; i++) {
    gl.enableVertexAttribArray(i)
    gl.vertexAttribPointer(i, 3, gl.SHORT, !!i, 12, 6 * i)
  }
  function tex(i, key) {
    gl.activeTexture(gl.TEXTURE0 + i)
    gl.bindTexture(gl.TEXTURE_2D, gl.createTexture())
    gl.uniform1i(loc[key], i)
    for (const axis of [gl.TEXTURE_WRAP_S, gl.TEXTURE_WRAP_T])
      gl.texParameteri(gl.TEXTURE_2D, axis, gl.CLAMP_TO_EDGE)
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR)
  }
  gl.pixelStorei(gl.UNPACK_COLORSPACE_CONVERSION_WEBGL, gl.NONE)
  await Promise.all(
    textures.map(async (im, i) => {
      await im.decode()
      tex(i, i ? 'front' : 'rear')
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, im)
      gl.generateMipmap(gl.TEXTURE_2D)
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR_MIPMAP_LINEAR)
    }),
  )
  tex(2, 'scene')
  gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, 1, 1, 0, gl.RGBA, gl.UNSIGNED_BYTE, null)
  gl.enable(gl.DEPTH_TEST)
  gl.clearColor(0, 0, 0, 0)
  let lastW = 0,
    lastH = 0
  return function draw() {
    const ratio = Math.min(
      Math.max(1.55, devicePixelRatio),
      2,
      1580 / Math.max(1, cv.clientWidth, cv.clientHeight),
    )
    const W = Math.round(cv.clientWidth * ratio),
      H = Math.round(cv.clientHeight * ratio)
    if (!W || !H) return
    if (lastW !== W || lastH !== H) {
      cv.width = W
      cv.height = H
      lastW = W
      lastH = H
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, W, H, 0, gl.RGBA, gl.UNSIGNED_BYTE, null)
    }
    gl.viewport(0, 0, W, H)
    gl.clear(gl.COLOR_BUFFER_BIT | gl.DEPTH_BUFFER_BIT)
    const t = detail ? 0 : spread
    const groupIndex = isButton() ? (housing.checked ? 7 : 3) : detail
    const visible = groupIndex ? detailGroups[groupIndex] : vis
    gl.uniform1i(loc.detail, detail)
    let s = pixels(W, H) * 2
    gl.uniformMatrix3fv(loc.basis, false, mat)
    gl.uniform3f(loc.focus, focus[0], focus[1], focus[2] + t * 10.5)
    gl.uniform2f(loc.scale, s / W, s / H)
    gl.uniform2f(loc.pan, pan[0], pan[1])
    gl.uniform2f(loc.px, 1 / W, 1 / H)
    gl.uniform1f(loc.assembled, visible[2] && visible[1] ? Math.max(0, 1 - t * 6) : 0)
    // Composite tinted parts back to front over the actual assembly.
    const compare = isButton() && projection.value === '10'
    const lift = (id, g) => [0, 26, 38, 0, id === 5 ? 18 : id === 6 ? 9 : 3, 12, 8, 4, 0, -14][g]
    const depth = ([, , g, i]) =>
      mat[2] * ([0, 0, 0, 16, -16][i] + (i === 3 ? 9 : i === 4 ? -9 : 0) * t) +
      mat[5] * [0, 0, 11.56, 11, 11][i] +
      mat[8] * ([2.8, -5.2, 8, -3, -3][i] + t * lift(i, g))
    const solid = [],
      transparent = []
    for (const item of data.b) {
      const [, , group, id] = item
      if (!visible[group]) continue
      if (detail === 4 && group === 5 && ![29, 81, 82].includes(id)) continue
      ;(paint[id]?.m ? transparent : solid).push(item)
    }
    transparent.sort((a, b) => depth(a) - depth(b))
    for (const [offset, count, g, id, c] of [...solid, ...transparent]) {
      const q = detail === 4 && id === 0 ? null : paint[id]
      gl.uniform1i(loc.medium, q?.m || 0)
      if (q?.m) {
        gl.uniform1f(loc.trans, q.t / 100)
        gl.copyTexSubImage2D(gl.TEXTURE_2D, 0, 0, 0, 0, 0, W, H)
      }
      const z = lift(id, g)

      const press = detail === 3 ? +travel.value / 100 : 0
      const shift = id === 3 ? press : id === 183 ? Math.max(0, press - 0.10) : 0
      const slide = detail === 7 ? +travel.value / 100 : 0
      const along = id === 4 ? slide : id === 186 ? Math.max(0, slide - 0.10) : 0
      gl.uniform1f(loc.insetX, compare ? (id === 3 ? -0.2 : id === 4 ? 0.2 : 0) : 0)
      const apart = id === 3 ? 9 : id === 4 ? -9 : 0
      gl.uniform3f(loc.delta, apart * t - shift, along, z * t)
      gl.uniform1i(loc.id, id)
      gl.uniform3fv(loc.color, q ? toneRGB(q.h) : c)
      gl.drawElements(gl.TRIANGLES, count, gl.UNSIGNED_INT, offset)
    }
  }
}
