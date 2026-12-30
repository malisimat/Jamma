#version 330 core

in vec2 UV;
out vec4 ColorOUT;
uniform float Opacity;
uniform float Grayscale;

uniform sampler2D TextureSampler;

void main()
{
    ColorOUT = texture(TextureSampler, UV);
    float gray = dot(ColorOUT.rgb, vec3(0.2126, 0.7152, 0.0722));
    ColorOUT.rgb = mix(ColorOUT.rgb, vec3(gray), Grayscale);
    ColorOUT.a *= Opacity;
}
