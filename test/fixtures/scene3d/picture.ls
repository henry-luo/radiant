import s: lambda.scene
// a picture draws a red square on blue with the view's camera; the shown plane reports, as white, that
// the picture's centre is red, its edge blue and (with mipmaps) its 1×1 level a blue-heavy mix. The
// square sits in front of the shown plane, so drawing it into the view too would turn the centre red.
// `flat` drops the mip chain (blue reports 0); limit and overflow exercise the eight-picture boundary (SH8).
let mode=sys.proc.self.env.SCENE3D_PICTURE_TEST
let VERTEX="void main(){gl_Position=projection_matrix*view_matrix*model_matrix*instance_matrix*vec4(position,1.0);}"
let READ="uniform sampler2D mirror;void main(){vec4 c=texture(mirror,vec2(0.5)),e=texture(mirror,vec2(0.02)),
 m=textureLod(mirror,vec2(0.5),6.0);fragment_color=vec4(c.r>0.9&&c.b<0.1?1.0:0.0,e.b>0.9&&e.r<0.1&&e.a>0.9?1.0:0.0,
 m.r>0.05&&m.r<0.25&&m.b>0.7?1.0:0.0,1.0);}"
fn reader(id) element => s.shader_material(VERTEX,READ,{mirror:"mirror"},{id:id,side:'double'})
let square=<mesh position:[0.0,0.0,1.0],s.plane([2.0,2.0,1.0]);
 if (mode == "self") reader("self-reader") else s.material('basic',{color:"#ff0000"})>
fn picture(id,children) element => <picture id:id,width:64,height:64,mipmaps:mode != "flat",background:"#0000ff",
 for (c in children) c>
let held=if (mode == "nested") [square,picture("inner",[])]
 else if (mode == "camera") [square,<camera id:"inner-camera",type:'perspective',position:[0.0,0.0,6.0]>]
 else [square]
let picture_count=if (mode == "overflow") 9 else if (mode == "limit") 8 else 1
let pictures=if (mode == "size") [<picture id:"mirror",width:0,height:64,square>]
 else [for (i in 1 to picture_count) picture(if (i == 1) "mirror" else "extra-"++string(i),held)];
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"picture-stage",width:160,height:120,camera:"camera",background:"#000000",'max-pixel-ratio':1.0,
  <camera id:"camera",type:'perspective',position:[0.0,0.0,6.0],target:[0.0,0.0,0.0],fov:54.0,near:0.1,far:30.0>;
  for (p in pictures) p;
  <mesh s.plane([8.0,8.0,1.0]);reader("reader")>> >>
