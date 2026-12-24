/* vitaGL converts non-sampler glUniform1i/1iv values to floats.
 * Convert masks to integers in Cg only at the bitwise operation. */
static const char* sVertexShader =
    "uniform float uThrough;\n"
    "uniform float4 uModel[4], uProj[4];\n"
    "uniform float4 uViewport;\n" /* xscale, yscale, xcenter, ycenter */
    "uniform float2 uZ;\n"        /* zscale, zcenter */
    "uniform float2 uOffset;\n"
    "uniform float2 uTarget;\n"
    "uniform float4 uTexTransform;\n"
    "uniform float uLighting;\n"
    "uniform float4 uAmbient, uMatEmissive, uMatAmbient, uMatDiffuse;\n"
    "uniform float uColorMaterial;\n"
    "uniform float uLightEnabled[4];\n"
    "uniform float3 uLightDir[4];\n"
    "uniform float4 uLightDiffuse[4];\n"
    "uniform float4 uLightAmbient[4];\n"
    "void main(float3 aPos : POSITION, float2 aUv : TEXCOORD0, float4 aColor : COLOR0,\n"
    "          float3 aNormal : NORMAL, out float4 position : POSITION,\n"
    "          out float4 vColor : COLOR0, out float2 vUv : TEXCOORD0) {\n"
    "    float2 scale = float2(2.0, -2.0) / uTarget;\n"
    "    float2 origin = float2(-1.0, 1.0);\n"
    "    if (uThrough != 0) {\n"
    "        position = float4(aPos.xy * scale + origin, aPos.z * (2.0 / 65535.0) - 1.0, 1.0);\n"
    "        vUv = aUv;\n"
    "        vColor = aColor;\n"
    "    } else {\n"
    /* Fast3D supplies model-view coordinates. GU_VIEW is always identity. */
    "        float4 eye = uModel[0]*aPos.x + uModel[1]*aPos.y + uModel[2]*aPos.z + uModel[3];\n"
    "        float4 clipPos = uProj[0]*eye.x + uProj[1]*eye.y + uProj[2]*eye.z + uProj[3]*eye.w;\n"
    /* Keep the projection homogeneous. Avoid dividing by W, rounding to
     * GE depth units and multiplying by W again on the GPU. */
    "        float2 center = (uViewport.zw - uOffset) * scale + origin;\n"
    "        float2 xy = clipPos.xy * (uViewport.xy * scale) + clipPos.w * center;\n"
    "        float z = clipPos.z * uZ.x + clipPos.w * uZ.y;\n"
    "        position = float4(xy, 2.0 * clamp(z, 0.0, max(clipPos.w, 0.0)) - clipPos.w, clipPos.w);\n"
    "        vUv = aUv * uTexTransform.xy + uTexTransform.zw;\n"
    "        if (uLighting != 0) {\n"
    "            float4 matA = (int(uColorMaterial) & 1) != 0 ? aColor : uMatAmbient;\n"
    "            float4 matD = (int(uColorMaterial) & 2) != 0 ? aColor : uMatDiffuse;\n"
    "            float3 n = uModel[0].xyz*aNormal.x + uModel[1].xyz*aNormal.y + uModel[2].xyz*aNormal.z;\n"
    "            float nn = dot(n, n);\n"
    "            n = nn > 0.0 ? n * rsqrt(nn) : float3(0.0, 0.0, 0.0);\n"
    "            float3 c = uMatEmissive.rgb + uAmbient.rgb * matA.rgb;\n"
    "            for (int i = 0; i < 4; i++) {\n"
    "                if (uLightEnabled[i] != 0) {\n"
    "                    float3 l = uLightDir[i];\n"
    "                    c += uLightAmbient[i].rgb * matA.rgb +\n"
    "                         uLightDiffuse[i].rgb * matD.rgb * max(dot(n, l), 0.0);\n"
    "                }\n"
    "            }\n"
    "            vColor = clamp(float4(c, uAmbient.a * matA.a), 0.0, 1.0);\n"
    "        } else {\n"
    "            vColor = aColor;\n"
    "        }\n"
    "    }\n"
    "}\n";

/* Plain shaded and modulated draws never kill a fragment. Keep discard
 * out of this program entirely so the GPU can reject hidden pixels early. */
static const char* sModulateShader =
    "uniform float uTexEnabled, uTcc;\n"
    "uniform sampler2D uTex;\n"
    "float4 main(float4 vColor : COLOR0, float2 vUv : TEXCOORD0) : COLOR {\n"
    "    if (uTexEnabled == 0) return vColor;\n"
    "    float4 t = tex2D(uTex, vUv);\n"
    "    return saturate(float4(vColor.rgb * t.rgb, uTcc != 0 ? vColor.a * t.a : vColor.a));\n"
    "}\n";

static const char* sFragmentShader =
    "uniform float uTexEnabled;\n"
    "uniform sampler2D uTex;\n"
    "uniform float uTfx, uTcc;\n"
    "uniform float4 uEnvColor;\n"
    "uniform float uAlphaCutoff;\n"
    "float4 main(float4 vColor : COLOR0, float2 vUv : TEXCOORD0) : COLOR {\n"
    "    float4 v = vColor;\n"
    "    float4 c = v;\n"
    "    if (uTexEnabled != 0) {\n"
    "        float4 t = tex2D(uTex, vUv);\n"
    "        bool rgba = uTcc != 0;\n"
    "        if (uTfx == 0) {\n"        /* MODULATE */
    "            c = float4(v.rgb * t.rgb, rgba ? v.a * t.a : v.a);\n"
    "        } else if (uTfx == 1) {\n" /* DECAL */
    "            c = float4(rgba ? lerp(v.rgb, t.rgb, t.a) : t.rgb, v.a);\n"
    "        } else if (uTfx == 2) {\n" /* BLEND */
    "            c = float4(lerp(v.rgb, uEnvColor.rgb, t.rgb), rgba ? v.a * t.a : v.a);\n"
    "        } else if (uTfx == 3) {\n" /* REPLACE */
    "            c = float4(t.rgb, rgba ? t.a : v.a);\n"
    "        } else {\n"                /* ADD */
    "            c = float4(v.rgb + t.rgb, rgba ? v.a * t.a : v.a);\n"
    "        }\n"
    "        c = clamp(c, 0.0, 1.0);\n"
    "    }\n"
    "    if (c.a < uAlphaCutoff) discard;\n"
    "    return c;\n"
    "}\n";
