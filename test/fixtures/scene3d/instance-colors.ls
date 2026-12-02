// Built-in instance tints must survive winding splits and transparent sorting.
import s: lambda.scene
fn matrix(x,y,mirror=false) => [if (mirror) -1.0 else 1.0,0.0,0.0,0.0,0.0,1.0,0.0,0.0,0.0,0.0,1.0,0.0,x,y,0.0,1.0]
let opaque=s.material('basic',{color:"#ffffff"})
let transparent=s.material('basic',{color:"#ffffff",transparent:true,opacity:0.5})
let test=sys.proc.self.env.SCENE3D_TEST_INSTANCE_COLORS
let colors=if (test == "length") [1.0,0.0] else if (test == "negative") [-1.0,0.0,0.0,0.0,1.0,0.0,0.0,0.0,1.0]
 else [1.0,0.0,0.0,0.0,1.0,0.0,0.0,0.0,1.0];
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"scene",width:600,height:400,camera:"camera",background:"#000000",'max-pixel-ratio':1.0,
  <camera id:"camera",type:'orthographic',position:[0.0,0.0,6.0],target:[0.0,0.0,0.0],view_height:4.0,near:0.1,far:40.0>;
  <mesh instances:[matrix(-2.0,1.0)^,matrix(0.0,1.0,true)^,matrix(2.0,1.0)^],
   'instance-colors':colors,s.plane([0.8,0.8,1.0]);opaque>;
  <mesh instances:[matrix(-2.0,-1.0)^], 'instance-colors':[1.0,1.0,0.0],s.plane([0.8,0.8,1.0]);opaque>;
  <mesh position:[0.0,-1.0,0.0],s.plane([0.8,0.8,1.0]);opaque>;
  <mesh instances:[matrix(1.6,-1.0)^,matrix(2.4,-1.0)^],
   'instance-colors':[1.0,0.0,0.0,0.0,0.0,1.0],s.plane([0.6,0.6,1.0]);transparent>;
  s.clip("camera-motion",[s.track("camera.position",[0.0,2.0],[0.0,0.0,6.0,0.5,0.0,6.0],'vector')^],{duration:2.0,autoplay:true})^> >>
