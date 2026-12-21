// Compiled object packs (bve/AssetPack): a package's models compiled and read back give the same
// meshes and animated objects as parsing their files, and a package shipped with only the pack
// (its CSVs gone) still loads.
#include "bve/AssetPack.hpp"
#include "bve/MeshBuilder.hpp"
#include "bve/ObjectLibrary.hpp"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;
using namespace ots;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

void write(const fs::path& f, const char* text) {
    fs::create_directories(f.parent_path());
    std::ofstream(f) << text;
}

// same triangles: every parsed triangle's corners appear in the packed mesh's triangle at the
// same index (positions to 1e-6, normals to 1/127, the same uv)
bool sameMesh(const StaticMesh& a, const StaticMesh& b) {
    if (a.parts.size() != b.parts.size()) return false;
    for (std::size_t p = 0; p < a.parts.size(); ++p) {
        const SubMesh &x = a.parts[p], &y = b.parts[p];
        if (x.indices.size() != y.indices.size() || x.material.color != y.material.color || x.material.blend != y.material.blend || x.doubleSided != y.doubleSided)
            return false;
        for (std::size_t i = 0; i < x.indices.size(); ++i) {
            const MeshVertex &u = x.vertices[x.indices[i]], &v = y.vertices[y.indices[i]];
            if (glm::length(u.pos - v.pos) > 1e-6f || glm::length(u.normal - v.normal) > 0.02f || u.uv != v.uv) return false;
        }
    }
    return true;
}

} // namespace

int main() {
    const fs::path root = fs::temp_directory_path() / "ots-assetpack-test";
    fs::remove_all(root);
    write(root / "assets/box.csv", "CreateMeshBuilder\nCube, 1, 2, 3\nSetColor, 200, 100, 50\n"
                                   "CreateMeshBuilder\nAddVertex, 0, 0, 0\nAddVertex, 1, 0, 0\nAddVertex, 1, 1, 0\nAddVertex, 0, 1, 0\nAddFace2, 0, 1, 2, 3\n"
                                   "LoadTexture, tex.png\nSetTextureCoordinates, 0, 0, 1\nSetTextureCoordinates, 1, 0.1, 1\nSetTextureCoordinates, 2, 0.1, 0\n"
                                   "SetTextureCoordinates, 3, 0, 0\nSetBlendMode, Additive\n");
    write(root / "assets/tex.png", "");
    write(root / "assets/door.animated", "[Object]\nStates = box.csv\nTranslateZFunction = 0.95 * platformdoors\n\n"
                                         "[Object]\nStates = box.csv, box.csv\nStateFunction = if[minute < 30, 0, 1]\nTextureShiftXFunction = Mod[hour, 10] * 0.1\n");
    AssetPackStats st;
    const auto pack = ensureAssetPack({root, root / "cache", true}, &st);
    check(pack && *pack && st.objects == 2 && st.animated == 1 && st.failed == 0, "compiles the package's two models");
    if (!pack || !*pack) return 1;

    const auto parsed = loadCsvB3d(root / "assets/box.csv");
    const auto packed = (*pack)->mesh(root / "assets/box.csv");
    check(parsed && packed && sameMesh(*parsed, *packed), "static mesh: same triangles, materials and uv");
    check(packed && packed->parts.size() == 2 && packed->parts[1].material.texture == (root / "assets/tex.png").string(), "texture path resolved against the package");

    ObjectLibrary a, b;
    const auto def0 = loadAnimated(root / "assets/door.animated", a);
    const auto def1 = (*pack)->animated(root / "assets/door.animated", b);
    check(def0 && def1 && def0->parts.size() == def1->parts.size() && def1->parts.size() == 2, "animated object: same parts");
    if (def0 && def1 && def1->parts.size() == 2) {
        check(b[def1->parts[0].states[0]].path == root / "assets/box.csv", "state objects by their package paths");
        struct Ctx final : FunctionContext {
            double variable(Var v, int) const override { return v == Var::PlatformDoors ? 0.5 : v == Var::Minute ? 40.0 : v == Var::Hour ? 13.0 : 0.0; }
        } ctx;
        const double t0 = def0->parts[0].translateFn[2]->evaluate(ctx, 0.0), t1 = def1->parts[0].translateFn[2]->evaluate(ctx, 0.0);
        const double s1 = def1->parts[1].stateFn->evaluate(ctx, 0.0), x1 = def1->parts[1].textureShiftFn[0]->evaluate(ctx, 0.0);
        check(std::abs(t0 - t1) < 1e-12 && std::abs(t1 - 0.475) < 1e-12, "bytecode function: same value as the parsed one");
        check(s1 == 1.0 && std::abs(x1 - 0.3) < 1e-12, "bytecode if / Mod / variables");
    }

    // shipped with only the pack: the library loads the models from it
    fs::remove(root / "assets/box.csv"), fs::remove(root / "assets/door.animated");
    ObjectLibrary lib;
    const auto shipped = ensureAssetPack({root, root / "cache"});
    check(shipped && *shipped, "the shipped assets.otsassets opens without the sources");
    if (shipped && *shipped) lib.addPack(*shipped);
    const ObjectId door = lib.intern(root / "assets/door.animated");
    check(lib.load(door) && lib[door].anim && lib.load(lib[door].anim->parts[0].states[0]) && lib.packLoads() == 2, "objects load from the pack");

    // a damaged pack is refused, not read past its end
    std::string bytes;
    {
        std::ifstream in(root / "assets.otsassets", std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
    }
    check(!AssetPack::open(bytes.substr(0, bytes.size() / 2), root), "a cut pack is refused");
    fs::remove_all(root);
    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures ? 1 : 0;
}
