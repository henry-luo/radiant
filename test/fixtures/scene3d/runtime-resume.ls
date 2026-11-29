// D10.1.7: time spent in a paused input handler is not simulation debt.
import dom
import physics: lambda.physics
import runtime: lambda.scene3d.runtime
import s: lambda.scene3d
import scene_dom: lambda.scene3d.dom

view <fixture> state marker: 0 {
    <main id: "owner", *[
        <button id: "load", "Pause, load and resume">,
        <button id: "replace", "Pause, load and replace">,
        <scene3d id: "scene", camera: "camera", width: 128, height: 128, *[
            physics.world({state: 'playing'}),
            <camera id: "camera", type: 'perspective', position: [0.0, 0.0, 5.0], target: [0.0, 0.0, 0.0]>,
            physics.body("body", [physics.collider("shape", 'box', {size: [1.0, 1.0, 1.0]}),
                <mesh <geometry type: 'box', size: [1.0, 1.0, 1.0]><material type: 'basic', color: "#ff0000">>], {type: 'fixed'})]>]>
}
on click(evt) {
    let scene = dom.get_element_by_id(dom.root_node(evt.target), "scene")
    runtime.pause(scene)^
    let start = clock()
    while (clock() - start < 2.25) { }
    if (dom.get_attribute(evt.target, "id") == "replace") {
        let owner = dom.get_element_by_id(dom.root_node(evt.target), "owner")
        dom.remove_child(owner, scene)
        let replacement = s.scene([physics.world({state: 'playing'}),
            s.camera({id: "new-camera", position: [0.0, 0.0, 5.0], target: [0.0, 0.0, 0.0]}),
            physics.body("new-body", [physics.collider("new-shape", 'box', {size: [1.0, 1.0, 1.0]})], {type: 'fixed'})],
            {id: "new-scene", camera: "new-camera", width: 128, height: 128})
        let new_scene = scene_dom.mount(owner, replacement)^
        runtime.pause(new_scene)^
        runtime.play(new_scene)^
        return 'handled'
    }
    runtime.play(scene)^
    return 'handled'
}
<html <head <style "html,body{margin:0}scene3d{display:block;width:128px;height:128px}">> <body apply(<fixture>)>>
