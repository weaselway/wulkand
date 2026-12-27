#version 450
/* a full-screen triangle at depth -0.5, only visible with negativeOneToOne */
void main() { gl_Position = vec4(gl_VertexIndex == 1 ? 3 : -1, gl_VertexIndex == 2 ? 3 : -1, -0.5, 1); }
