"""Assertions over real pre-swap images and production observations."""
from pathlib import Path
from array import array
from PIL import Image, ImageFilter


def capture(app, prefix):
    shot = app.op('snapshot', prefix=str(prefix))['snapshot']
    image = Image.frombytes('RGBA', (shot['width'], shot['height']),
                           Path(shot['rgba_path']).read_bytes()).transpose(Image.Transpose.FLIP_TOP_BOTTOM)
    image.save(prefix.with_suffix('.png'))
    # Keep the raw native depth orientation. Both observations use the same one.
    depth_path = shot.get('depth_path', shot.get('depth_f32_path'))
    if depth_path is None:
        raise AssertionError('snapshot has no actual depth artifact: ' + str(shot))
    depth = Path(depth_path).read_bytes()
    return shot, image, depth


def white_delta(before, after, depth):
    width,height=before.size
    a,b=before.convert('RGB').tobytes(),after.convert('RGB').tobytes()
    values=array('f');values.frombytes(depth)
    mask=bytearray(width*height)
    for y in range(height):
        for x in range(600,width):
            i=y*width+x;k=i*3
            if values[(height-1-y)*width+x]<.999999 and min(b[k:k+3])>=220 and min(a[k:k+3])<200:
                mask[i]=255
    return Image.frombytes('L',before.size,bytes(mask))


def visible_contour(before, after, before_depth, after_depth, color):
    if before_depth != after_depth:
        raise AssertionError('hover changed the real scene depth')
    delta = white_delta(before, after, before_depth)
    count = delta.histogram()[255]
    if count < 30:
        raise AssertionError(f'no visible white contour: {count} pixels')
    channels=[channel.tobytes() for channel in before.convert('RGB').split()]
    material=bytearray()
    for r,g,b in zip(*channels):
        # Material hue must survive the renderer's dark diffuse/ambient shading;
        # the brighter seed-selection threshold is not an outline oracle.
        match=(b>20 and b>r*1.5 and b>g*1.2) if color=='blue' else (r>20 and r>g*1.2 and g>b*1.3)
        material.append(255 if match else 0)
    vicinity=Image.frombytes('L',before.size,bytes(material)).filter(ImageFilter.MaxFilter(7))
    wrong_material=sum(1 for d,v in zip(delta.tobytes(),vicinity.tobytes()) if d and not v)
    if wrong_material:
        raise AssertionError(f'white contour outside seeded visible material: {wrong_material} pixels')
    return dict(new_white_pixels=count, wrong_material_pixels=wrong_material, changed_depth_pixels=0)


def unchanged_paint(before, after):
    def values(state):
        return [(v['volume_id'], v['paint_annotations'], v['annotation_token']) for v in state['volumes']]
    if values(before) != values(after):
        raise AssertionError('read-only hover modified actual painting')
    selectors_before, selectors_after = before['painter']['selectors'], after['painter']['selectors']
    keys = ('source_geometry_deferred', 'paint_state_deferred', 'fill_host_bytes', 'fill_content_revision')
    if [[s[k] for k in keys] for s in selectors_before] != [[s[k] for k in keys] for s in selectors_after]:
        raise AssertionError('hover materialized or changed the production selector')
    if not all(s['paint_state_deferred'] and s['source_geometry_deferred'] for s in selectors_after):
        raise AssertionError('the original large-model selector must remain deferred')


def hover_state(app):
    return app.op('page_hover', action='state', observation='activity')['page_hover']


def assert_hidden(app, baseline_image, baseline_depth, prefix):
    app.op('render', observation='activity')
    state = hover_state(app)
    if state.get('ready') or state.get('state') == 'pending':
        raise AssertionError('old hover request remains publishable: ' + str(state))
    shot, image, depth = capture(app, prefix)
    if baseline_depth != depth:
        raise AssertionError('clearing contour changed model depth')
    count = white_delta(baseline_image, image, depth).histogram()[255]
    if count:
        raise AssertionError(f'old contour still visible after cancellation: {count} pixels')
    return dict(state=state, stale_white_pixels=count, snapshot=shot)
