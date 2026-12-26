#version 450
/* every channel differs, so swapped channels and shifted rows are visible */
layout(location = 0) out vec4 c;
void main() { ivec2 p = ivec2(gl_FragCoord.xy); c = vec4(ivec4(p.x + p.y * 7, p.x * 3 + p.y, p.x ^ p.y, p.y * 5) & 255) / 255.0; }
