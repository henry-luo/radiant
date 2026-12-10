// SH9: geometry attributes reach a shader material from location 8, then its instance data follows.
// Two instances of a quad read `tint` (vec3), `weight` (float) and `glow` (vec2) per vertex and `shift`
// and `lift` per instance: the left one is yellow (red from tint×weight, green from glow.y) and the
// right one white (lift adds blue). Misplaced lanes or locations change those colors. The other modes
// are refused scenes.
let mode=sys.proc.self.env.SCENE3D_ATTRIBUTE_TEST
let VERTEX="out vec3 shade;void main(){shade=vec3(tint.r*weight,glow.y,lift);
 gl_Position=vec4(position.xy*0.4+vec2(shift,0.0),0.0,1.0);}"
let FRAGMENT="in vec3 shade;void main(){fragment_color=vec4(shade,1.0);}"
fn per_vertex(values) => [for (i in 0 to 3, v in values) v]
let streams=if (mode == "width") {tint:[1.0,0.0,0.0, 1.0,0.0,0.0],weight:per_vertex([1.0]),glow:per_vertex([0.25,1.0])}
 else if (mode == "many") {tint:per_vertex([1.0,0.0,0.0]),weight:per_vertex([1.0]),glow:per_vertex([0.25,1.0]),
  a:per_vertex([0.0]),b:per_vertex([0.0])}
 else {tint:per_vertex([1.0,0.0,0.0]),weight:per_vertex([1.0]),glow:per_vertex([0.25,1.0])}
let quad=<geometry id:"quad",type:'buffer',positions:[-1.0,-1.0,0.0, 1.0,-1.0,0.0, 1.0,1.0,0.0, -1.0,1.0,0.0],
 indices:[0,1,2, 0,2,3],attributes:streams>
let basic=<material type:'basic',color:"#ffffff">
let shaded=<material type:'shader',vertex:VERTEX,fragment:FRAGMENT,side:'double'>
let drawn=if (mode == "points") <points geometry:"quad",basic>
 else if (mode == "colors") <mesh geometry:"quad",instances:[[1.0,0.0,0.0,0.0, 0.0,1.0,0.0,0.0, 0.0,0.0,1.0,0.0, 0.0,0.0,0.0,1.0]],
  'instance-colors':[1.0,1.0,1.0],basic>
 else <mesh geometry:"quad",'instance-count':2,'instance-data':{shift:[-0.5,0.5],lift:[0.0,1.0]},shaded>;
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"attribute-stage",width:160,height:120,camera:"camera",background:"#000000",'max-pixel-ratio':1.0,
  <camera id:"camera",type:'perspective',position:[0.0,0.0,6.0],target:[0.0,0.0,0.0],fov:54.0,near:0.1,far:30.0>;
  <resources quad>;
  drawn>>>
