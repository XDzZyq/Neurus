vec4 StudioTint(vec4 color)
{
	return vec4(color.rgb * vec3(1.0, 0.92, 0.82), color.a);
}
