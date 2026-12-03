// Premultiplied shader colors should add without darkening the destination.
import s: lambda.scene
let vertex="void main(){gl_Position=projection_matrix*view_matrix*model_matrix*vec4(position,1.0);}"
let fragment="void main(){fragment_color=vec4(0.08,0.02,0.01,0.2);}"
let test=sys.proc.self.env.SCENE3D_TEST_BLEND
let mode=if (test == "invalid") 'multiply' else if (test == "opaque") 'additive' else 'normal';
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"scene",width:600,height:400,camera:"camera",background:"#204060",'max-pixel-ratio':1.0,
  <camera id:"camera",type:'orthographic',position:[0.0,0.0,6.0],target:[0.0,0.0,0.0],view_height:4.0,near:0.1,far:40.0>;
  <resources
   s.shader_material(vertex,fragment,{}, {id:"normal",transparent:test != "opaque",'blend-mode':mode});
   s.shader_material(vertex,fragment,{}, {id:"additive",transparent:true,'blend-mode':'additive'})>;
  <mesh position:[0.0,0.0,0.0],material:"normal",s.plane([1.2,1.2,1.0])>;
  <mesh position:[2.0,0.0,0.0],material:"additive",s.plane([1.2,1.2,1.0])>;
  <mesh position:[2.0,0.0,0.1],material:"additive",s.plane([0.6,0.6,1.0])>> >>
