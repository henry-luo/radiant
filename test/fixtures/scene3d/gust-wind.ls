// Profile positions are checked against the analytic two-frequency wind.
import s: lambda.scene
let test=sys.proc.self.env.SCENE3D_TEST_GUST
let profile=if (test == "invalid") 'unknown' else 'gust'
let lateral=if (test == "negative") -1.0 else 0.5
let surface=s.geometry([-0.5,19.0,0.0,0.5,19.0,0.0,0.5,21.0,0.0,-0.5,19.0,0.0,0.5,21.0,0.0,-0.5,21.0,0.0],
 {uvs:[0.0,1.0,1.0,1.0,1.0,1.0,0.0,1.0,1.0,1.0,0.0,1.0]});
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"scene",width:600,height:400,camera:"camera",background:"#000000",'max-pixel-ratio':1.0,
  <camera id:"camera",type:'orthographic',position:[0.0,20.0,30.0],target:[0.0,20.0,0.0],view_height:10.0,near:0.1,far:60.0>;
  <mesh position:[-2.0,0.0,0.0],surface;
   s.material('basic',{id:"gust",color:"#ff0000",'wind-profile':profile,'wind-strength':1.0,'wind-height':20.0,'wind-frequency':1.0,'wind-lateral':lateral})>;
  <mesh position:[2.0,0.0,0.0],surface;
   s.material('basic',{id:"flutter",color:"#00ff00",'wind-profile':'gust-flutter','wind-strength':1.0,'wind-height':20.0,'wind-frequency':1.0,'wind-lateral':0.5,'wind-flutter':0.5})>;
  s.clip("gust-motion",[s.track("gust.wind-phase",[0.0,2.0],[0.0,2.5])^,s.track("flutter.wind-phase",[0.0,2.0],[0.0,2.5])^],{duration:2.0,autoplay:true})^> >>
