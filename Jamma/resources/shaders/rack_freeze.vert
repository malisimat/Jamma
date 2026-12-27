#version 330 core

layout(location = 0) in vec2 PositionIN;
uniform mat4 MVP;
uniform vec4 RackFrame;
out vec2 pixel;

void main()
{
    pixel = PositionIN * RackFrame.xy;
    gl_Position = MVP * vec4(PositionIN, 0.0, 1.0);
}
