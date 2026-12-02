// Bypass package normalization to exercise native skin profile diagnostics.
import s: lambda.scene
let control=sys.proc.self.env.SCENE3D_SKIN_TEST
let indices=[0,0,0,0,0,0,0,0,0,0,0,0]
let weights=[1.0,0.0,0.0,0.0,1.0,0.0,0.0,0.0,1.0,0.0,0.0,0.0]
let geometry=s.geometry([-1.0,-1.0,0.0,1.0,-1.0,0.0,0.0,1.0,0.0],{
 'skin-indices':indices,'skin-weights':weights,
 *:if (control == "morph") {'morph-positions':[0.0,0.0,0.0,0.0,0.0,0.0,0.0,0.0,0.0]} else {}})
let uniforms=if (control == "collision") {scene_skin_palette:0.0} else {}
let material=s.shader_material("void main(){gl_Position=vec4(position,1.0);}",
 "void main(){fragment_color=vec4(1.0);}",uniforms,
 {'skin-input':if (control == "missing") false else if (control == "invalid") "yes" else true})
let options={skeleton:"rig",*:if (control == "data") {'instance-data':{seed:[0.0]}} else
 if (control == "morph") {'morph-weights':[0.0]} else {}};
<html <body (s.scene([s.camera({id:"camera"}),<skeleton id:"rig",<bone id:"bone">>,s.mesh(geometry,material,options)^],
 {id:"stage",camera:"camera",width:160,height:120}))>>
