#include <array>
#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "math_runtime.h"
#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <random>
#include "checked_alloc.h"

/* ── Helpers ──────────────────────────────────────────────────────────── */
namespace {
// Lengths square in double: in f32 the squares of components beyond ~1.8e19 overflow to inf
// (and below ~1e-19 vanish), so normalize([3e19,4e19,0]) came out as the zero vector.
static inline float64_t sq(float32_t v) { return static_cast<float64_t>(v) * static_cast<float64_t>(v); }
static inline float32_t v3len(float32_t x, float32_t y, float32_t z) { return static_cast<float32_t>(sqrt(sq(x) + sq(y) + sq(z))); }
}  // namespace

/* ── vec2 ─────────────────────────────────────────────────────────────── */
void  aiml_math_vec2_add      (const AimlVec2* a, const AimlVec2* b, AimlVec2* o) { o->x=a->x+b->x; o->y=a->y+b->y; }
void  aiml_math_vec2_sub      (const AimlVec2* a, const AimlVec2* b, AimlVec2* o) { o->x=a->x-b->x; o->y=a->y-b->y; }
void  aiml_math_vec2_mul      (const AimlVec2* a, const AimlVec2* b, AimlVec2* o) { o->x=a->x*b->x; o->y=a->y*b->y; }
void  aiml_math_vec2_scale    (const AimlVec2* a, float32_t s, AimlVec2* o)            { o->x=a->x*s;    o->y=a->y*s;   }
void  aiml_math_vec2_div      (const AimlVec2* a, float32_t s, AimlVec2* o)            { o->x=a->x/s;    o->y=a->y/s;   }
void  aiml_math_vec2_neg      (const AimlVec2* a,           AimlVec2* o)            { o->x=-a->x;     o->y=-a->y;    }
float32_t aiml_math_vec2_dot      (const AimlVec2* a, const AimlVec2* b)               { return a->x*b->x + a->y*b->y; }
float32_t aiml_math_vec2_length   (const AimlVec2* a)                                   { return static_cast<float32_t>(sqrt(sq(a->x) + sq(a->y))); }
float32_t aiml_math_vec2_length_sq(const AimlVec2* a)                                   { return a->x*a->x + a->y*a->y; }
void  aiml_math_vec2_normalize(const AimlVec2* a, AimlVec2* o) {
    const float32_t len = aiml_math_vec2_length(a);
    if (len < 1e-8F) { o->x=0; o->y=0; return; }
    o->x=a->x/len; o->y=a->y/len;
}
void  aiml_math_vec2_lerp    (const AimlVec2* a, const AimlVec2* b, float32_t t, AimlVec2* o) {
    o->x=a->x+(b->x-a->x)*t; o->y=a->y+(b->y-a->y)*t;
}
float32_t aiml_math_vec2_distance(const AimlVec2* a, const AimlVec2* b) {
    const float32_t dx=a->x-b->x;
    const float32_t dy=a->y-b->y;
    return sqrtf(dx*dx+dy*dy);
}
float32_t aiml_math_vec2_angle   (const AimlVec2* a) { return atan2f(a->y, a->x); }
void  aiml_math_vec2_perp    (const AimlVec2* a, AimlVec2* o) { o->x=-a->y; o->y=a->x; }
int32_t   aiml_math_vec2_eq      (const AimlVec2* a, const AimlVec2* b) { return a->x==b->x && a->y==b->y; }

/* ── vec3 ─────────────────────────────────────────────────────────────── */
void  aiml_math_vec3_add      (const AimlVec3* a, const AimlVec3* b, AimlVec3* o) {
    o->x=a->x+b->x; o->y=a->y+b->y; o->z=a->z+b->z; o->_w=0;
}
void  aiml_math_vec3_sub      (const AimlVec3* a, const AimlVec3* b, AimlVec3* o) {
    o->x=a->x-b->x; o->y=a->y-b->y; o->z=a->z-b->z; o->_w=0;
}
void  aiml_math_vec3_mul      (const AimlVec3* a, const AimlVec3* b, AimlVec3* o) {
    o->x=a->x*b->x; o->y=a->y*b->y; o->z=a->z*b->z; o->_w=0;
}
void  aiml_math_vec3_scale    (const AimlVec3* a, float32_t s, AimlVec3* o) {
    o->x=a->x*s; o->y=a->y*s; o->z=a->z*s; o->_w=0;
}
void  aiml_math_vec3_div      (const AimlVec3* a, float32_t s, AimlVec3* o) {
    o->x=a->x/s; o->y=a->y/s; o->z=a->z/s; o->_w=0;
}
void  aiml_math_vec3_neg      (const AimlVec3* a, AimlVec3* o) {
    o->x=-a->x; o->y=-a->y; o->z=-a->z; o->_w=0;
}
float32_t aiml_math_vec3_dot      (const AimlVec3* a, const AimlVec3* b) {
    return a->x*b->x + a->y*b->y + a->z*b->z;
}
void  aiml_math_vec3_cross    (const AimlVec3* a, const AimlVec3* b, AimlVec3* o) {
    o->x = a->y*b->z - a->z*b->y;
    o->y = a->z*b->x - a->x*b->z;
    o->z = a->x*b->y - a->y*b->x;
    o->_w = 0;
}
float32_t aiml_math_vec3_length   (const AimlVec3* a)                    { return v3len(a->x,a->y,a->z); }
float32_t aiml_math_vec3_length_sq(const AimlVec3* a)                    { return a->x*a->x+a->y*a->y+a->z*a->z; }
void  aiml_math_vec3_normalize(const AimlVec3* a, AimlVec3* o) {
    const float32_t len = aiml_math_vec3_length(a);
    if (len < 1e-8F) { o->x=0; o->y=0; o->z=0; o->_w=0; return; }
    o->x=a->x/len; o->y=a->y/len; o->z=a->z/len; o->_w=0;
}
void  aiml_math_vec3_lerp     (const AimlVec3* a, const AimlVec3* b, float32_t t, AimlVec3* o) {
    o->x=a->x+(b->x-a->x)*t; o->y=a->y+(b->y-a->y)*t; o->z=a->z+(b->z-a->z)*t; o->_w=0;
}
float32_t aiml_math_vec3_distance (const AimlVec3* a, const AimlVec3* b) {
    const float32_t dx=a->x-b->x;
    const float32_t dy=a->y-b->y;
    const float32_t dz=a->z-b->z;
    return sqrtf(dx*dx+dy*dy+dz*dz);
}
void  aiml_math_vec3_reflect  (const AimlVec3* v, const AimlVec3* n, AimlVec3* o) {
    const float32_t d = 2.0F * aiml_math_vec3_dot(v, n);
    o->x=v->x-d*n->x; o->y=v->y-d*n->y; o->z=v->z-d*n->z; o->_w=0;
}
void  aiml_math_vec3_refract  (const AimlVec3* v, const AimlVec3* n, float32_t eta, AimlVec3* o) {
    const float32_t nd = aiml_math_vec3_dot(n, v);
    const float32_t k  = 1.0F - eta*eta*(1.0F - nd*nd);
    if (k < 0.0F) { o->x=0; o->y=0; o->z=0; o->_w=0; }
    else {
        const float32_t s = eta*nd + sqrtf(k);
        o->x=eta*v->x-s*n->x; o->y=eta*v->y-s*n->y; o->z=eta*v->z-s*n->z; o->_w=0;
    }
}
int32_t   aiml_math_vec3_eq       (const AimlVec3* a, const AimlVec3* b) {
    return a->x==b->x && a->y==b->y && a->z==b->z;
}

/* ── vec4 ─────────────────────────────────────────────────────────────── */
void  aiml_math_vec4_add  (const AimlVec4* a, const AimlVec4* b, AimlVec4* o) {
    o->x=a->x+b->x; o->y=a->y+b->y; o->z=a->z+b->z; o->w=a->w+b->w;
}
void  aiml_math_vec4_sub  (const AimlVec4* a, const AimlVec4* b, AimlVec4* o) {
    o->x=a->x-b->x; o->y=a->y-b->y; o->z=a->z-b->z; o->w=a->w-b->w;
}
void  aiml_math_vec4_mul  (const AimlVec4* a, const AimlVec4* b, AimlVec4* o) {
    o->x=a->x*b->x; o->y=a->y*b->y; o->z=a->z*b->z; o->w=a->w*b->w;
}
void  aiml_math_vec4_scale(const AimlVec4* a, float32_t s, AimlVec4* o) {
    o->x=a->x*s; o->y=a->y*s; o->z=a->z*s; o->w=a->w*s;
}
void  aiml_math_vec4_div  (const AimlVec4* a, float32_t s, AimlVec4* o) {
    o->x=a->x/s; o->y=a->y/s; o->z=a->z/s; o->w=a->w/s;
}
void  aiml_math_vec4_neg  (const AimlVec4* a, AimlVec4* o) {
    o->x=-a->x; o->y=-a->y; o->z=-a->z; o->w=-a->w;
}
void  aiml_math_vec4_lerp (const AimlVec4* a, const AimlVec4* b, float32_t t, AimlVec4* o) {
    o->x=a->x+(b->x-a->x)*t; o->y=a->y+(b->y-a->y)*t;
    o->z=a->z+(b->z-a->z)*t; o->w=a->w+(b->w-a->w)*t;
}
int32_t   aiml_math_vec4_eq   (const AimlVec4* a, const AimlVec4* b) {
    return a->x==b->x && a->y==b->y && a->z==b->z && a->w==b->w;
}

/* ── quat ─────────────────────────────────────────────────────────────── */
void aiml_math_quat_identity(AimlQuat* o) { o->x=0; o->y=0; o->z=0; o->w=1; }

void aiml_math_quat_axis_angle(const AimlVec3* axis, float32_t angle, AimlQuat* o) {
    const float32_t s = sinf(angle * 0.5F);
    o->x = axis->x * s;
    o->y = axis->y * s;
    o->z = axis->z * s;
    o->w = cosf(angle * 0.5F);
}

void aiml_math_quat_euler(float32_t ex, float32_t ey, float32_t ez, AimlQuat* o) {
    /* XYZ order */
    const float32_t cx=cosf(ex*0.5F);
    const float32_t sx=sinf(ex*0.5F);
    const float32_t cy=cosf(ey*0.5F);
    const float32_t sy=sinf(ey*0.5F);
    const float32_t cz=cosf(ez*0.5F);
    const float32_t sz=sinf(ez*0.5F);
    o->x = sx*cy*cz + cx*sy*sz;
    o->y = cx*sy*cz - sx*cy*sz;
    o->z = cx*cy*sz + sx*sy*cz;
    o->w = cx*cy*cz - sx*sy*sz;
}

void aiml_math_quat_mul(const AimlQuat* a, const AimlQuat* b, AimlQuat* o) {
    o->x = a->w*b->x + a->x*b->w + a->y*b->z - a->z*b->y;
    o->y = a->w*b->y - a->x*b->z + a->y*b->w + a->z*b->x;
    o->z = a->w*b->z + a->x*b->y - a->y*b->x + a->z*b->w;
    o->w = a->w*b->w - a->x*b->x - a->y*b->y - a->z*b->z;
}

void aiml_math_quat_normalize(const AimlQuat* q, AimlQuat* o) {
    const float32_t len = static_cast<float32_t>(sqrt(sq(q->x) + sq(q->y) + sq(q->z) + sq(q->w)));
    if (len < 1e-8F) { o->x=0; o->y=0; o->z=0; o->w=1; return; }
    o->x=q->x/len; o->y=q->y/len; o->z=q->z/len; o->w=q->w/len;
}

void aiml_math_quat_inverse(const AimlQuat* q, AimlQuat* o) {
    /* conjugate / length^2  */
    const float32_t ls = q->x*q->x + q->y*q->y + q->z*q->z + q->w*q->w;
    if (ls < 1e-16F) { o->x=0; o->y=0; o->z=0; o->w=1; return; }
    o->x=-q->x/ls; o->y=-q->y/ls; o->z=-q->z/ls; o->w=q->w/ls;
}

void aiml_math_quat_rotate_vec3(const AimlQuat* q, const AimlVec3* v, AimlVec3* o) {
    /* Rodrigues' rotation formula: q v q* */
    const float32_t qx=q->x;
    const float32_t qy=q->y;
    const float32_t qz=q->z;
    const float32_t qw=q->w;
    const float32_t vx=v->x;
    const float32_t vy=v->y;
    const float32_t vz=v->z;
    const float32_t tx = 2*(qy*vz - qz*vy);
    const float32_t ty = 2*(qz*vx - qx*vz);
    const float32_t tz = 2*(qx*vy - qy*vx);
    o->x = vx + qw*tx + qy*tz - qz*ty;
    o->y = vy + qw*ty + qz*tx - qx*tz;
    o->z = vz + qw*tz + qx*ty - qy*tx;
    o->_w = 0;
}

void aiml_math_quat_lerp(const AimlQuat* a, const AimlQuat* b, float32_t t, AimlQuat* o) {
    o->x=a->x+(b->x-a->x)*t; o->y=a->y+(b->y-a->y)*t;
    o->z=a->z+(b->z-a->z)*t; o->w=a->w+(b->w-a->w)*t;
    aiml_math_quat_normalize(o, o);
}

void aiml_math_quat_slerp(const AimlQuat* a, const AimlQuat* b, float32_t t, AimlQuat* o) {
    float32_t dot = a->x*b->x + a->y*b->y + a->z*b->z + a->w*b->w;
    AimlQuat bb = *b;
    if (dot < 0.0F) { bb.x=-bb.x; bb.y=-bb.y; bb.z=-bb.z; bb.w=-bb.w; dot=-dot; }
    if (dot > 0.9995F) { aiml_math_quat_lerp(a, &bb, t, o); return; }
    const float32_t theta0 = acosf(dot);
    const float32_t theta  = theta0 * t;
    const float32_t s0 = cosf(theta) - dot * sinf(theta) / sinf(theta0);
    const float32_t s1 = sinf(theta) / sinf(theta0);
    o->x = s0*a->x + s1*bb.x;
    o->y = s0*a->y + s1*bb.y;
    o->z = s0*a->z + s1*bb.z;
    o->w = s0*a->w + s1*bb.w;
}

void aiml_math_quat_to_mat4(const AimlQuat* q, AimlMat4* o) {
    const float32_t x=q->x;
    const float32_t y=q->y;
    const float32_t z=q->z;
    const float32_t w=q->w;
    const float32_t x2=x*2;
    const float32_t y2=y*2;
    const float32_t z2=z*2;
    const float32_t xx=x*x2;
    const float32_t xy=x*y2;
    const float32_t xz=x*z2;
    const float32_t yy=y*y2;
    const float32_t yz=y*z2;
    const float32_t zz=z*z2;
    const float32_t wx=w*x2;
    const float32_t wy=w*y2;
    const float32_t wz=w*z2;
    /* column-major */
    o->m[0]=1-(yy+zz); o->m[1]=xy+wz;     o->m[2]=xz-wy;     o->m[3]=0;
    o->m[4]=xy-wz;     o->m[5]=1-(xx+zz); o->m[6]=yz+wx;     o->m[7]=0;
    o->m[8]=xz+wy;     o->m[9]=yz-wx;     o->m[10]=1-(xx+yy);o->m[11]=0;
    o->m[12]=0;        o->m[13]=0;        o->m[14]=0;        o->m[15]=1;
}

void aiml_math_mat4_to_quat(const AimlMat4* m, AimlQuat* o) {
    /* Shepperd's method */
    const float32_t trace = m->m[0]+m->m[5]+m->m[10];
    if (trace > 0) {
        const float32_t s = 0.5F / sqrtf(trace+1.0F);
        o->w = 0.25F/s;
        o->x = (m->m[6]-m->m[9])*s;
        o->y = (m->m[8]-m->m[2])*s;
        o->z = (m->m[1]-m->m[4])*s;
    } else if (m->m[0]>m->m[5] && m->m[0]>m->m[10]) {
        const float32_t s = 2.0F * sqrtf(1.0F+m->m[0]-m->m[5]-m->m[10]);
        o->w = (m->m[6]-m->m[9])/s;
        o->x = 0.25F*s;
        o->y = (m->m[4]+m->m[1])/s;
        o->z = (m->m[8]+m->m[2])/s;
    } else if (m->m[5]>m->m[10]) {
        const float32_t s = 2.0F * sqrtf(1.0F+m->m[5]-m->m[0]-m->m[10]);
        o->w = (m->m[8]-m->m[2])/s;
        o->x = (m->m[4]+m->m[1])/s;
        o->y = 0.25F*s;
        o->z = (m->m[9]+m->m[6])/s;
    } else {
        const float32_t s = 2.0F * sqrtf(1.0F+m->m[10]-m->m[0]-m->m[5]);
        o->w = (m->m[1]-m->m[4])/s;
        o->x = (m->m[8]+m->m[2])/s;
        o->y = (m->m[9]+m->m[6])/s;
        o->z = 0.25F*s;
    }
}

/* ── mat4 ─────────────────────────────────────────────────────────────── */
/* Column-major: m[col*4 + row]  i.e. m[c][r] */
namespace {
inline float32_t& mat_at(AimlMat4* mp, int32_t r, int32_t c) { return mp->m[c * 4 + r]; }
inline float32_t mat_at(const AimlMat4* mp, int32_t r, int32_t c) { return mp->m[c * 4 + r]; }
}  // namespace

void aiml_math_mat4_identity(AimlMat4* o) {
    aiml::rt::mem_fill(o, 0, sizeof(AimlMat4));
    mat_at(o,0,0) = 1.0F; mat_at(o,1,1) = 1.0F; mat_at(o,2,2) = 1.0F; mat_at(o,3,3) = 1.0F;
}

void aiml_math_mat4_mul(const AimlMat4* a, const AimlMat4* b, AimlMat4* o) {
    for (int32_t r=0; r<4; r++) {
        for (int32_t c=0; c<4; c++) {
            float32_t s=0;
            for (int32_t k=0; k<4; k++) { s += mat_at(a,r,k) * mat_at(b,k,c); }
            mat_at(o,r,c) = s;
        }
    }
}

void aiml_math_mat4_mul_vec4(const AimlMat4* m, const AimlVec4* v, AimlVec4* o) {
    o->x = mat_at(m,0,0)*v->x + mat_at(m,0,1)*v->y + mat_at(m,0,2)*v->z + mat_at(m,0,3)*v->w;
    o->y = mat_at(m,1,0)*v->x + mat_at(m,1,1)*v->y + mat_at(m,1,2)*v->z + mat_at(m,1,3)*v->w;
    o->z = mat_at(m,2,0)*v->x + mat_at(m,2,1)*v->y + mat_at(m,2,2)*v->z + mat_at(m,2,3)*v->w;
    o->w = mat_at(m,3,0)*v->x + mat_at(m,3,1)*v->y + mat_at(m,3,2)*v->z + mat_at(m,3,3)*v->w;
}

void aiml_math_mat4_translate(const AimlVec3* v, AimlMat4* o) {
    aiml_math_mat4_identity(o);
    mat_at(o,0,3) = v->x; mat_at(o,1,3) = v->y; mat_at(o,2,3) = v->z;
}

void aiml_math_mat4_rotate_x(float32_t a, AimlMat4* o) {
    aiml_math_mat4_identity(o);
    const float32_t c=cosf(a);
    const float32_t s=sinf(a);
    mat_at(o,1,1)=c; mat_at(o,1,2)=-s;
    mat_at(o,2,1)=s; mat_at(o,2,2)= c;
}
void aiml_math_mat4_rotate_y(float32_t a, AimlMat4* o) {
    aiml_math_mat4_identity(o);
    const float32_t c=cosf(a);
    const float32_t s=sinf(a);
    mat_at(o,0,0)= c; mat_at(o,0,2)=s;
    mat_at(o,2,0)=-s; mat_at(o,2,2)=c;
}
void aiml_math_mat4_rotate_z(float32_t a, AimlMat4* o) {
    aiml_math_mat4_identity(o);
    const float32_t c=cosf(a);
    const float32_t s=sinf(a);
    mat_at(o,0,0)=c; mat_at(o,0,1)=-s;
    mat_at(o,1,0)=s; mat_at(o,1,1)= c;
}
void aiml_math_mat4_rotate(const AimlVec3* axis, float32_t angle, AimlMat4* o) {
    AimlQuat q;
    aiml_math_quat_axis_angle(axis, angle, &q);
    aiml_math_quat_to_mat4(&q, o);
}

void aiml_math_mat4_scale(const AimlVec3* v, AimlMat4* o) {
    aiml_math_mat4_identity(o);
    mat_at(o,0,0)=v->x; mat_at(o,1,1)=v->y; mat_at(o,2,2)=v->z;
}

void aiml_math_mat4_perspective(float32_t fov, float32_t aspect, float32_t nearZ, float32_t farZ, AimlMat4* o) {
    aiml::rt::mem_fill(o, 0, sizeof(AimlMat4));
    const float32_t f = 1.0F / tanf(fov * 0.5F);
    mat_at(o,0,0) = f / aspect;
    mat_at(o,1,1) = f;
    mat_at(o,2,2) = (farZ + nearZ) / (nearZ - farZ);
    mat_at(o,2,3) = (2.0F * farZ * nearZ) / (nearZ - farZ);
    mat_at(o,3,2) = -1.0F;
}

void aiml_math_mat4_ortho(float32_t l, float32_t r, float32_t b, float32_t t, float32_t nearZ, float32_t farZ, AimlMat4* o) {
    aiml::rt::mem_fill(o, 0, sizeof(AimlMat4));
    mat_at(o,0,0) =  2.0F/(r-l);
    mat_at(o,1,1) =  2.0F/(t-b);
    mat_at(o,2,2) = -2.0F/(farZ-nearZ);
    mat_at(o,0,3) = -(r+l)/(r-l);
    mat_at(o,1,3) = -(t+b)/(t-b);
    mat_at(o,2,3) = -(farZ+nearZ)/(farZ-nearZ);
    mat_at(o,3,3) = 1.0F;
}

void aiml_math_mat4_lookat(const AimlVec3* eye, const AimlVec3* center, const AimlVec3* up, AimlMat4* o) {
    /* f = normalize(center - eye) */
    AimlVec3 f;
    AimlVec3 s;
    AimlVec3 u;
    f.x=center->x-eye->x; f.y=center->y-eye->y; f.z=center->z-eye->z; f._w=0;
    aiml_math_vec3_normalize(&f, &f);
    aiml_math_vec3_cross(&f, up, &s);
    aiml_math_vec3_normalize(&s, &s);
    aiml_math_vec3_cross(&s, &f, &u);

    aiml::rt::mem_fill(o, 0, sizeof(AimlMat4));
    mat_at(o,0,0)= s.x; mat_at(o,0,1)= s.y; mat_at(o,0,2)= s.z;
    mat_at(o,1,0)= u.x; mat_at(o,1,1)= u.y; mat_at(o,1,2)= u.z;
    mat_at(o,2,0)=-f.x; mat_at(o,2,1)=-f.y; mat_at(o,2,2)=-f.z;
    mat_at(o,0,3)=-(s.x*eye->x+s.y*eye->y+s.z*eye->z);
    mat_at(o,1,3)=-(u.x*eye->x+u.y*eye->y+u.z*eye->z);
    mat_at(o,2,3)= (f.x*eye->x+f.y*eye->y+f.z*eye->z);
    mat_at(o,3,3)= 1.0F;
}

void aiml_math_mat4_transpose(const AimlMat4* m, AimlMat4* o) {
    for (int32_t r=0; r<4; r++) {
        for (int32_t c=0; c<4; c++)
            mat_at(o,r,c) = mat_at(m,c,r);
    }
}

void aiml_math_mat4_inverse(const AimlMat4* m, AimlMat4* o) {
    /* Cofactor expansion (correct for 4x4) */
    const float32_t* const s = m->m;
    std::array<float32_t, 16> inv{};
    inv[0]  =  s[5]*s[10]*s[15]-s[5]*s[11]*s[14]-s[9]*s[6]*s[15]+s[9]*s[7]*s[14]+s[13]*s[6]*s[11]-s[13]*s[7]*s[10];
    inv[4]  = -s[4]*s[10]*s[15]+s[4]*s[11]*s[14]+s[8]*s[6]*s[15]-s[8]*s[7]*s[14]-s[12]*s[6]*s[11]+s[12]*s[7]*s[10];
    inv[8]  =  s[4]*s[9]*s[15] -s[4]*s[11]*s[13]-s[8]*s[5]*s[15]+s[8]*s[7]*s[13]+s[12]*s[5]*s[11]-s[12]*s[7]*s[9];
    inv[12] = -s[4]*s[9]*s[14] +s[4]*s[10]*s[13]+s[8]*s[5]*s[14]-s[8]*s[6]*s[13]-s[12]*s[5]*s[10]+s[12]*s[6]*s[9];
    inv[1]  = -s[1]*s[10]*s[15]+s[1]*s[11]*s[14]+s[9]*s[2]*s[15]-s[9]*s[3]*s[14]-s[13]*s[2]*s[11]+s[13]*s[3]*s[10];
    inv[5]  =  s[0]*s[10]*s[15]-s[0]*s[11]*s[14]-s[8]*s[2]*s[15]+s[8]*s[3]*s[14]+s[12]*s[2]*s[11]-s[12]*s[3]*s[10];
    inv[9]  = -s[0]*s[9]*s[15] +s[0]*s[11]*s[13]+s[8]*s[1]*s[15]-s[8]*s[3]*s[13]-s[12]*s[1]*s[11]+s[12]*s[3]*s[9];
    inv[13] =  s[0]*s[9]*s[14] -s[0]*s[10]*s[13]-s[8]*s[1]*s[14]+s[8]*s[2]*s[13]+s[12]*s[1]*s[10]-s[12]*s[2]*s[9];
    inv[2]  =  s[1]*s[6]*s[15] -s[1]*s[7]*s[14] -s[5]*s[2]*s[15]+s[5]*s[3]*s[14]+s[13]*s[2]*s[7] -s[13]*s[3]*s[6];
    inv[6]  = -s[0]*s[6]*s[15] +s[0]*s[7]*s[14] +s[4]*s[2]*s[15]-s[4]*s[3]*s[14]-s[12]*s[2]*s[7] +s[12]*s[3]*s[6];
    inv[10] =  s[0]*s[5]*s[15] -s[0]*s[7]*s[13] -s[4]*s[1]*s[15]+s[4]*s[3]*s[13]+s[12]*s[1]*s[7] -s[12]*s[3]*s[5];
    inv[14] = -s[0]*s[5]*s[14] +s[0]*s[6]*s[13] +s[4]*s[1]*s[14]-s[4]*s[2]*s[13]-s[12]*s[1]*s[6] +s[12]*s[2]*s[5];
    inv[3]  = -s[1]*s[6]*s[11] +s[1]*s[7]*s[10] +s[5]*s[2]*s[11]-s[5]*s[3]*s[10]-s[9]*s[2]*s[7]  +s[9]*s[3]*s[6];
    inv[7]  =  s[0]*s[6]*s[11] -s[0]*s[7]*s[10] -s[4]*s[2]*s[11]+s[4]*s[3]*s[10]+s[8]*s[2]*s[7]  -s[8]*s[3]*s[6];
    inv[11] = -s[0]*s[5]*s[11] +s[0]*s[7]*s[9]  +s[4]*s[1]*s[11]-s[4]*s[3]*s[9] -s[8]*s[1]*s[7]  +s[8]*s[3]*s[5];
    inv[15] =  s[0]*s[5]*s[10] -s[0]*s[6]*s[9]  -s[4]*s[1]*s[10]+s[4]*s[2]*s[9] +s[8]*s[1]*s[6]  -s[8]*s[2]*s[5];
    float32_t det = s[0]*inv[0]+s[1]*inv[4]+s[2]*inv[8]+s[3]*inv[12];
    if (det == 0.0F) {
        // No inverse exists.  The input is returned unchanged (spec/43_0 §6) — said out loud,
        // because a caller that multiplies on with it gets a wrong transform otherwise.
        aiml::rt::err_print("[math-ERROR] mat4_inverse: matrix is singular (determinant 0) — input returned unchanged\n");
        aiml::rt::mem_copy(o, m, sizeof(AimlMat4));
        return;
    }
    det = 1.0F/det;
    for (int32_t i=0; i<16; i++) { o->m[i] = inv[i]*det; }
}

void* aiml_math_mat4_to_buffer(const AimlMat4* m) {
    AimlMathBuffer* const buf = static_cast<AimlMathBuffer*>(aiml_xmalloc(sizeof(AimlMathBuffer)));
    buf->size      = 16 * static_cast<int>(sizeof(float));
    buf->capacity  = 16 * static_cast<int>(sizeof(float));
    buf->read_idx  = 0;
    buf->write_idx = 16 * static_cast<int>(sizeof(float));
    buf->data      = static_cast<float*>(aiml::rt::mem_alloc(16 * sizeof(float)));
    aiml::rt::mem_copy(buf->data, m->m, 16 * sizeof(float));
    return static_cast<void*>(buf);
}

float32_t aiml_math_mat4_get(const AimlMat4* m, int32_t row, int32_t col) { return mat_at(m, row, col); }
void  aiml_math_mat4_set(AimlMat4* m, int32_t row, int32_t col, float32_t v) { mat_at(m, row, col) = v; }

/* ── ivec ─────────────────────────────────────────────────────────────── */
void aiml_math_ivec2_add    (const AimlIVec2* a, const AimlIVec2* b, AimlIVec2* o) { o->x=a->x+b->x; o->y=a->y+b->y; }
void aiml_math_ivec2_div    (const AimlIVec2* a, int32_t s, AimlIVec2* o)           {
    // A zero divisor would raise SIGFPE and kill the whole program; so would INT_MIN/-1 (overflow).
    // Report it and degrade to a defined result instead of crashing — the math runtime already
    // takes this non-aborting line elsewhere (e.g. mat4_inverse on a singular matrix).
    if (s == 0) {
        aiml::rt::err_print("[math-ERROR] ivec2 idiv by zero — result set to (0,0)\n");
        o->x = 0; o->y = 0;
        return;
    }
    const int32_t kIntMin = -2147483647 - 1;
    o->x = (a->x == kIntMin && s == -1) ? kIntMin : a->x / s;
    o->y = (a->y == kIntMin && s == -1) ? kIntMin : a->y / s;
}
void aiml_math_ivec2_to_vec2(const AimlIVec2* a, AimlVec2* o)                       { o->x=static_cast<float>(a->x); o->y=static_cast<float>(a->y); }
void aiml_math_vec2_to_ivec2(const AimlVec2*  a, AimlIVec2* o)                      { o->x=static_cast<int32_t>(floorf(a->x)); o->y=static_cast<int32_t>(floorf(a->y)); }   // floor, spec/43_0 §9
void aiml_math_ivec3_add    (const AimlIVec3* a, const AimlIVec3* b, AimlIVec3* o) { o->x=a->x+b->x; o->y=a->y+b->y; o->z=a->z+b->z; o->_w=0; }

/* ── list / raw-array reductions ──────────────────────────────────────── */
float32_t aiml_math_fmin_list(const float32_t* d, int32_t n) {
    float32_t ret_val = 0.0F;
    if (!(n <= 0)) {
        float32_t r = d[0];
        for (int32_t i = 1; i < n; i++) { if (d[i] < r) { r = d[i]; } }
        ret_val = r;
    }
    return ret_val;
}
float32_t aiml_math_fmax_list(const float32_t* d, int32_t n) {
    float32_t ret_val = 0.0F;
    if (!(n <= 0)) {
        float32_t r = d[0];
        for (int32_t i = 1; i < n; i++) { if (d[i] > r) { r = d[i]; } }
        ret_val = r;
    }
    return ret_val;
}

/* ── random ───────────────────────────────────────────────────────────── */
namespace {
static std::mt19937& aiml_rng() {
    static thread_local std::mt19937 rng(std::random_device{}());
    return rng;
}
}  // namespace

extern "C" float32_t aiml_math_random_f32(float32_t lo, float32_t hi) {
    if (hi <= lo) { return lo; }
    std::uniform_real_distribution<float> dist(lo, hi);
    return dist(aiml_rng());
}

extern "C" int32_t aiml_math_random_int(int32_t lo, int32_t hi) {
    if (hi <= lo) { return lo; }
    std::uniform_int_distribution<int32_t> dist(lo, hi - 1);
    return dist(aiml_rng());
}

/* NOTE: aiml_math_random_hex (math.random_hex, CSPRNG via OpenSSL RAND_bytes)
 * lives in hash_runtime.cpp — the WASM runtime compiles this file but has no
 * OpenSSL, so the crypto-random impl must stay out of math_runtime.cpp. */
