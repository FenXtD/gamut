// SPDX-License-Identifier: Apache-2.0
// Writes the Alembic groom fixtures for tests/groom/groom_alembic_tests.cpp (ADR-1935).
#include <Alembic/AbcGeom/All.h>
#include <Alembic/AbcCoreOgawa/All.h>
#include <cmath>
#include <vector>
using namespace Alembic::AbcGeom;

static void linear(const char* path) {
    OArchive archive(Alembic::AbcCoreOgawa::WriteArchive(), path);
    OXform head(OObject(archive, kTop), "head");
    XformSample xs;
    xs.setTranslation(V3d(0.0, 150.0, 0.0)); // cm
    xs.setRotation(V3d(0, 1, 0), 90.0);
    head.getSchema().set(xs);
    OCurves curves(head, "scalp");
    const int n = 240, pts = 8;
    std::vector<V3f> p;
    std::vector<int32_t> nv, guide, group;
    std::vector<float> width;
    std::vector<V3f> color;
    for (int c = 0; c < n; ++c) {
        const float a = 6.2831853f * c / n;
        const V3f root(10.0f * std::cos(a), 0.0f, 10.0f * std::sin(a));
        for (int k = 0; k < pts; ++k) {
            p.push_back(root + V3f(0.0f, -20.0f * k / (pts - 1), 0.0f)); // 20 cm straight down
            width.push_back(0.01f - 0.006f * k / (pts - 1));            // 100 um root, 40 um tip
            color.push_back(V3f(0.1f, 0.05f, 0.02f) + V3f(0.2f, 0.1f, 0.05f) * (float(k) / (pts - 1)));
        }
        nv.push_back(pts);
        guide.push_back(c % 12 == 0 ? 1 : 0); // 20 guides
        group.push_back(c < n / 2 ? 0 : 1);
    }
    OCurvesSchema::Sample s(P3fArraySample(p), Int32ArraySample(nv), kLinear, kNonPeriodic,
                            OFloatGeomParam::Sample(FloatArraySample(width), kVertexScope));
    OCurvesSchema& schema = curves.getSchema();
    OCompoundProperty arb = schema.getArbGeomParams();
    OInt32GeomParam g(arb, "groom_guide", false, kUniformScope, 1);
    OInt32GeomParam gid(arb, "groom_group_id", false, kUniformScope, 1);
    OC3fGeomParam col(arb, "groom_color", false, kVertexScope, 1);
    schema.set(s);
    g.set(OInt32GeomParam::Sample(Int32ArraySample(guide), kUniformScope));
    gid.set(OInt32GeomParam::Sample(Int32ArraySample(group), kUniformScope));
    std::vector<C3f> c3(color.begin(), color.end());
    col.set(OC3fGeomParam::Sample(C3fArraySample(c3), kVertexScope));
}

static void bspline(const char* path) {
    OArchive archive(Alembic::AbcCoreOgawa::WriteArchive(), path);
    OCurves curves(OObject(archive, kTop), "fringe");
    const int n = 320, pts = 6;
    std::vector<V3f> p;
    std::vector<int32_t> nv;
    for (int c = 0; c < n; ++c) {
        const float x = -8.0f + 16.0f * c / (n - 1);
        for (int k = 0; k < pts; ++k) p.push_back(V3f(x, 170.0f - 3.0f * k, 9.0f + 0.5f * k));
        nv.push_back(pts);
    }
    std::vector<float> width{0.008f}; // constant: 80 um
    OCurvesSchema::Sample s(P3fArraySample(p), Int32ArraySample(nv), kCubic, kNonPeriodic,
                            OFloatGeomParam::Sample(FloatArraySample(width), kConstantScope), OV2fGeomParam::Sample(),
                            ON3fGeomParam::Sample(), kBsplineBasis);
    curves.getSchema().set(s);
}

int main(int argc, char** argv) {
    if (argc < 3) return 1;
    linear(argv[1]);
    bspline(argv[2]);
    return 0;
}
