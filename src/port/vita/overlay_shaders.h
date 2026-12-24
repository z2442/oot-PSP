/* vitaGL converts non-sampler glUniform1i/1iv values to floats.
 * Convert masks to integers in Cg only at the bitwise operation. */
static const char* sVertexShader =
    "uniform float2 uScreen;\n"
    "void main(float2 aPos : POSITION, float2 aUv : TEXCOORD0, float4 aColor : COLOR0,\n"
    "          out float4 pos : POSITION, out float2 vUv : TEXCOORD0, out float4 vColor : COLOR0) {\n"
    "    pos = float4(aPos / uScreen * float2(2,-2) + float2(-1,1), 0, 1);\n"
    "    vUv = aUv; vColor = aColor;\n"
    "}\n";

static const char* sFragmentShader =
    "uniform float uMode; uniform sampler2D uTex;\n"
    "float4 main(float2 vUv : TEXCOORD0, float4 vColor : COLOR0) : COLOR {\n"
    "    if (uMode == 0) return vColor;\n"
    "    float4 texel = tex2D(uTex, vUv);\n"
    "    if (uMode == 1) return float4(vColor.rgb, vColor.a * texel.a);\n"
    "    return texel * vColor;\n"
    "}\n";
