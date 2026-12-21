// Material test shader: shows only the material texture u_bild.
uniform sampler2D u_bild;

void main() {
    out_color = vec4(texture(u_bild, v_uv).rgb, 1.0);
}
