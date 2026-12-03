// Two clips animate more than 1,024 distinct properties in one scene.
import s: lambda.scene
import dom
import runtime: lambda.scene.runtime
let count=1400
fn moving(i) any^ => s.track("animated-"++string(i)^++".position",[0.0,1.0],
 [0.0,0.0,0.0,0.6,0.0,0.0],'vector')
let first=s.clip("first",[for (i in 0 to 699) moving(i)^],{duration:2.0,autoplay:true})
let latter=s.clip("last",[for (i in 700 to count-1) moving(i)^],{duration:2.0,autoplay:true});
view <many_binding_test> () any^ { <body
 <div id:"animation-state">;
 <scene id:"many-bindings",camera:"camera",width:320,height:240,background:"#000000",'tone-mapping':'none',
  s.camera({id:"camera",position:[0.0,0.0,3.0]});
  for (i in 0 to count-1) <group id:"animated-"++string(i)^,
   if (i == count-1) s.mesh(s.box(),s.material('basic',{color:"#ffffff"}))^ else null>;
  first;latter>> }
on keydown(evt) {
 let root=dom.root_node(evt.target)
 let stage=dom.get_element_by_id(root,"many-bindings")
 let snap=runtime.animation_snapshot(stage)^
 if (evt.key == "p") {
  let clip=[for (c in snap.clips where c.clip == "last") c][0]
  runtime.animation_commands(stage,{session:snap.session,generation:snap.generation,
   service_generation:snap.service_generation,world_identity:snap.world_identity,revision:snap.revision,
   sequence:int(snap.command_sequence)^+1,tick:snap.next_command_tick,
   commands:[{op:"rate",clip:clip.clip,identity:clip.identity,value:0.0}]})^
  return 'handled'
 }
 if (evt.key == "i") {
  dom.set_text_content(dom.get_element_by_id(root,"animation-state"),format(snap,'json')^)
  return 'handled'
 }
 return 'pass'
}
<html <head <style "html,body{margin:0}">> apply(<many_binding_test>)^>
