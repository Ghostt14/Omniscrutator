// The shaders for Dax. Light stays still while his head moves, and hair is bent here, not in script.
const lens = `uniform mat3 uTurn; uniform vec3 uAt; uniform vec3 uLens;
vec4 seen(vec3 w){ float d = uLens.z - w.z; return vec4(w.x*uLens.x, w.y*uLens.y, d*1.8572 - 8.5715, d); }`

const light = `
const vec3 KEY = vec3(-.4417,.6361,.6326), FILL = vec3(.8615,-.0906,.4996), RIM = vec3(.6103,.4069,-.6796);
float hash(vec3 p){ p = fract(p*.3183099 + .1); p *= 17.; return fract(p.x*p.y*p.z*(p.x + p.y + p.z)); }
float grain(vec3 x){ vec3 i = floor(x), f = fract(x); f = f*f*(3. - 2.*f);
  return mix(mix(mix(hash(i), hash(i + vec3(1,0,0)), f.x), mix(hash(i + vec3(0,1,0)), hash(i + vec3(1,1,0)), f.x), f.y),
             mix(mix(hash(i + vec3(0,0,1)), hash(i + vec3(1,0,1)), f.x), mix(hash(i + vec3(0,1,1)), hash(i + vec3(1,1,1)), f.x), f.y), f.z); }
// Skin lets some red light through, so the edge of the shadow is warm.
vec3 lit(vec3 base, vec3 n, vec3 v, float open, float gloss){
  vec3 wrap = vec3(.36,.17,.1), d = max((dot(n, KEY) + wrap)/(1. + wrap), 0.);
  float edge = pow(1. - max(dot(n, v), 0.), 3.5);
  vec3 c = base*(d*vec3(2.2,2.02,1.82)*mix(.55, 1., open) + max(dot(n, FILL), 0.)*vec3(.2,.27,.4)*open
    + mix(vec3(.1,.055,.045), vec3(.3,.29,.31), n.y*.5 + .5)*open);
  c += (.1 + edge)*max(dot(n, RIM) + .25, 0.)*vec3(.95,.62,.5)*.62*open;
  vec3 h = normalize(KEY + v);
  c += pow(max(dot(n, h), 0.), mix(14., 60., gloss))*mix(.03, .16, gloss)*vec3(1.,.95,.88)*open;
  // A soft window reflected in the shine.
  vec3 r = reflect(-v, n), a = normalize(cross(KEY, vec3(0,1,0))), b = cross(a, KEY);
  vec2 q = vec2(dot(r, a) - .02, dot(r, b));
  c += smoothstep(.34, .22, abs(q.x))*smoothstep(.4, .27, abs(q.y))*step(0., dot(r, KEY))*gloss*gloss*gloss*(.24 + edge)*vec3(1.,.97,.93);
  return c;
}
vec4 film(vec3 c){ c = clamp(c*(2.51*c + .03)/(c*(2.43*c + .59) + .14), 0., 1.); return vec4(pow(c, vec3(1./2.2)), 1.); }
const vec3 SKIN = vec3(.262,.11,.061);`

export const skin = [`${lens}
layout(location=0) in vec3 point; layout(location=1) in vec3 up; layout(location=2) in vec3 extra;
uniform float uSide; out vec3 vPoint, vUp, vSee; out vec3 vExtra;
void main(){ vec3 p = point*vec3(uSide,1,1), w = uTurn*p + uAt; vPoint = p; vUp = uTurn*(up*vec3(uSide,1,1)); vExtra = extra; vSee = vec3(0,0,uLens.z) - w; gl_Position = seen(w); }`,
`${light}
in vec3 vPoint, vUp, vSee; in vec3 vExtra; uniform sampler2D uCover; out vec4 color;
void main(){
  vec3 p = vPoint, n = normalize(vUp), v = normalize(vSee); float s = abs(p.x), front = smoothstep(.2,.5,p.z);
  bool ear = vExtra.y < 0.;
  vec3 base = SKIN*(.94 + .12*grain(p*9.) + .05*grain(p*46.));
  // Warmer where blood sits close to the skin, and paler over the top.
  float warm = ear ? .8 : max(exp(-dot(p - vec3(0,-.19,.93), p - vec3(0,-.19,.93))*22.), exp(-dot(vec3(s,p.yz) - vec3(.38,-.09,.52), vec3(s,p.yz) - vec3(.38,-.09,.52))*13.)*.75);
  base = mix(base, vec3(.35,.098,.056), warm*.42);
  base *= mix(vec3(1), vec3(1.12,1.14,1.16), smoothstep(.35,.95,p.y));
  float gloss = ear ? .3 : .34 + .5*smoothstep(.3,.75,p.y) + .2*exp(-dot(p - vec3(0,-.17,.97), p - vec3(0,-.17,.97))*90.);
  if (!ear) {
    // Tired eyes, lips and the line between them.
    base *= 1. - .26*front*exp(-dot((vec2(s,p.y) - vec2(.27,-.05))*vec2(1.,2.4), (vec2(s,p.y) - vec2(.27,-.05))*vec2(1.,2.4))*70.);
    float line = -.542 + p.x*p.x*1.5;
    float top = smoothstep(1.1,.86,length(vec2(p.x/.17,(p.y - line - .014)/.042))), low = smoothstep(1.1,.84,length(vec2(p.x/.15,(p.y - line + .038)/.05)));
    float lip = max(top, low)*front;
    base = mix(base, mix(vec3(.2,.066,.052), vec3(.34,.112,.088), low), lip*.85);
    gloss = mix(gloss, .55, low*front);
    base *= 1. - .8*front*smoothstep(.013,.003,abs(p.y - line))*smoothstep(.19,.14,s);
    float cover = texture(uCover, vExtra.yz).r, dots = smoothstep(.3,.75,grain(p*95.));
    cover *= mix(mix(.45,1.,dots), 1., smoothstep(.3,.8,cover));
    base = mix(base, vec3(.03,.021,.017), cover*.93);
    gloss *= 1. - cover*.9;
  }
  color = film(lit(base, n, v, vExtra.x, gloss));
}`]

export const eyes = [`${lens}
uniform vec4 uEye; uniform float uShut, uScared; out vec3 vBall, vUp, vSee;
void main(){
  int q = gl_VertexID/6, c = gl_VertexID%6; vec2 g = vec2(q%40, q/40) + vec2(c==1||c==2||c==4, c==2||c==4||c==5);
  float a = g.x/40.*6.2831853, b = g.y/28.*1.75; vec3 n = vec3(sin(b)*cos(a), sin(b)*sin(a), cos(b));
  float side = sign(uEye.x), x = n.x*side, lid = mix(.34 + .26*uScared, -.34, uShut) - .3*(x + .12)*(x + .12), low = -.44 - .14*uScared + .26*x*x;
  float out_ = max(smoothstep(-.02,.05,n.y - lid), smoothstep(-.02,.05,low - n.y));
  vec3 p = uEye.xyz + n*uEye.w*(1. + .07*out_), w = uTurn*p + uAt;
  vBall = n; vUp = uTurn*n; vSee = vec3(0,0,uLens.z) - w; gl_Position = seen(w); }`,
`${light}
in vec3 vBall, vUp, vSee; uniform vec4 uEye; uniform vec3 uGaze; uniform float uShut, uScared; out vec4 color;
void main(){
  vec3 e = normalize(vBall), n = normalize(vUp), v = normalize(vSee); float x = e.x*sign(uEye.x);
  float lid = mix(.34 + .26*uScared, -.34, uShut) - .3*(x + .12)*(x + .12), low = -.44 - .14*uScared + .26*x*x;
  float px = fwidth(e.y)*1.2 + .004, above = smoothstep(-px, px, e.y - lid), below = smoothstep(-px, px, low - e.y);
  float a = acos(clamp(dot(e, uGaze), -1., 1.)), soft = fwidth(a) + .012;
  vec3 white = vec3(.74,.68,.62)*(1. - .35*smoothstep(.5,1.,abs(x))), iris = mix(vec3(.03,.013,.008), vec3(.095,.04,.018), smoothstep(.2,.4,a)*(.7 + .6*grain(e*38.)));
  iris *= 1. - .75*smoothstep(.36,.46,a);
  vec3 ball = mix(iris, white, smoothstep(.46 - soft, .46 + soft, a));
  ball = mix(vec3(.004), ball, smoothstep(.2 - soft, .2 + soft, a));
  // The lid throws a shadow on the eye.
  ball *= mix(.3, 1., smoothstep(0., .3, lid - e.y))*mix(.65, 1., smoothstep(0., .12, e.y - low));
  vec3 c = ball*(max(dot(n, KEY)*.6 + .4, 0.)*1.75 + .24), h = normalize(KEY + v);
  c += smoothstep(.991,.9955,dot(n, normalize(KEY*.72 + v)))*vec3(1.1)*(1. - above);
  vec3 r = reflect(-v, n); c += pow(max(dot(n, h), 0.), 30.)*.1;
  float crease = smoothstep(.09,.0,abs(e.y - lid - .3))*.35;
  vec3 fold = lit(SKIN*vec3(.86,.8,.78)*(1. - crease), n, v, .85, .25);
  c = mix(c, fold, max(above, below));
  // Lashes.
  float lash = smoothstep(.075,.03,abs(e.y - lid - .02)) + .4*smoothstep(.035,.0,abs(e.y - low + .01));
  c = mix(c, vec3(.012,.008,.007), clamp(lash, 0., 1.)*.94);
  color = film(c);
}`]

export const hair = [`${lens}
layout(location=0) in vec4 aRoot; layout(location=1) in vec4 aUp; layout(location=2) in vec4 aDir; layout(location=3) in vec4 aKind;
uniform float uTime, uLoose, uFine, uScared; uniform vec3 uDown; uniform vec2 uTwist; uniform vec4 uMagnet;
out vec3 vAlong, vSee, vUp; out float vT, vSeed, vLong;
// Long hair rests on his head instead of passing through it.
vec3 outside(vec3 p){
  vec3 r = vec3(.7,.71,.81), q = (p - vec3(0,.3,-.07))/r; float l = length(q); if (l < 1.) p = vec3(0,.3,-.07) + q/l*r;
  r = vec3(.55,.68,.61); q = (p - vec3(0,-.33,.1))/r; l = length(q); if (l < 1.) p = vec3(0,-.33,.1) + q/l*r;
  return p; }
vec3 lane(float t, vec3 a, vec3 b, vec3 c, vec3 u, vec3 w, float curl){
  vec3 p = mix(mix(a, b, t), mix(b, c, t), t); float k = t*9. + aDir.w*6.2831853;
  p += (u*cos(k) + w*sin(k))*curl*t;
  return uLoose > .5 ? p : outside(p); }
void main(){
  float t = float(gl_VertexID/2)/6., side = float(gl_VertexID%2)*2. - 1., age = uTime - aUp.w;
  float grow = age <= 0. ? 0. : min(1., age/.42); grow = 1. - pow(1. - grow, 3.);
  float len = aRoot.w*grow; vec3 a = aRoot.xyz, dir = aDir.xyz;
  if (aKind.z > 1.5 && aKind.z < 2.5) a.y += .045*uScared;
  float hang = uLoose > .5 ? 0. : (1. - exp(-len*2.6));
  vec3 bend = normalize(dir*(1. - hang*.75) + uDown*hang + aUp.xyz*.12 + vec3(aDir.w - .5, 0., fract(aDir.w*7.) - .5)*.18*hang + 1e-4);
  bend += (cross(vec3(uTwist.y, uTwist.x, 0.), a)*1.6 + (uDown - vec3(0,-1,0))*step(uLoose,.5)*0.)*min(1., len*4.);
  vec3 mid = a + dir*len*.5, pull = uMagnet.xyz - mid - bend*len*.3; float d2 = dot(pull, pull);
  bend = normalize(bend + pull/sqrt(d2 + 1e-4)*uMagnet.w*1.5*exp(-d2*9.)*smoothstep(.02,.12,len));
  vec3 tip = mid + bend*len*.5, u = normalize(cross(dir, vec3(.31,.83,.46))), w = cross(dir, u);
  float curl = aKind.x*(uLoose > .5 ? 1. : 1. + hang*2.2);
  vec3 p = lane(t, a, mid, tip, u, w, curl), q = lane(t + .04, a, mid, tip, u, w, curl);
  vec3 wp = uTurn*p + uAt, along = uTurn*(q - p); along = length(along) > 1e-6 ? normalize(along) : vec3(0,1,0);
  vec3 see = vec3(0,0,uLens.z) - wp, across = normalize(cross(along, see) + 1e-5);
  float thick = max((uLoose > .5 ? .0036 : .0048)*aKind.y*(1. - t*t*.82), uFine*.42) * step(1e-4, len);
  wp += across*side*thick;
  vAlong = along; vSee = see; vUp = uTurn*aUp.xyz; vT = t; vSeed = aDir.w; vLong = len; gl_Position = seen(wp); }`,
`${light}
in vec3 vAlong, vSee, vUp; in float vT, vSeed, vLong; uniform float uLoose; out vec4 color;
void main(){
  vec3 t = normalize(vAlong), v = normalize(vSee), n = normalize(vUp); vec3 dark = mix(vec3(.006,.0045,.004), vec3(.016,.011,.0085), vSeed);
  float tl = dot(t, KEY), tr = dot(t, RIM), vol = uLoose > .5 ? .9 : max((dot(n, KEY) + .45)/1.45, 0.);
  float depth = uLoose > .5 ? 1. : mix(.22, 1., smoothstep(0., .75, vT));
  vec3 c = dark*(sqrt(max(1. - tl*tl, 0.))*vol*3. + .5)*depth;
  float th = dot(t, normalize(KEY + v)) + (vSeed - .5)*.22, sheen = pow(max(1. - th*th, 0.), 42.);
  c += sheen*vol*depth*vec3(.1,.088,.082)*(.3 + .7*vSeed);
  float back = pow(max(1. - abs(dot(n, v)), 0.), 2.)*max(dot(n, RIM) + .5, 0.);
  c += sqrt(max(1. - tr*tr, 0.))*back*depth*vec3(.085,.052,.042);
  color = film(c);
}`]

/** Horizontal scale, vertical scale and distance of the camera. */
export const screenOf = (far, tall, wide) => [far / tall / wide, far / tall, far]

/** Compiles a program and finds its uniforms. */
export function link(gl, [vertex, fragment]) {
  const program = gl.createProgram()
  for (const [kind, text] of [[gl.VERTEX_SHADER, vertex], [gl.FRAGMENT_SHADER, fragment]]) {
    const shader = gl.createShader(kind)
    gl.shaderSource(shader, `#version 300 es\nprecision highp float; precision highp int;\n${text}`)
    gl.compileShader(shader)
    gl.attachShader(program, shader)
  }
  gl.linkProgram(program)
  if (!gl.getProgramParameter(program, gl.LINK_STATUS)) {
    const why = gl.getAttachedShaders(program).map(s => gl.getShaderInfoLog(s)).join('') + gl.getProgramInfoLog(program)
    if (!gl.isContextLost()) throw Error(why)
  }
  const at = {}
  for (let i = 0; i < (gl.getProgramParameter(program, gl.ACTIVE_UNIFORMS) ?? 0); i++) { const { name } = gl.getActiveUniform(program, i); at[name] = gl.getUniformLocation(program, name) }
  return { program, at }
}