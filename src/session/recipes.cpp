// Recipe registry. Recipes are project JSON files from presets/recipes/*.json embedded at build time
// (see cmake/EmbedRecipes.cmake); extra ones are loaded from $VFXTOOL_RECIPE_DIR when set.
#include "session/session.h"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace vfx {

struct EmbeddedRecipe {
    const char* name;
    const unsigned char* data;
    size_t size;
};
// Defined in the generated recipes_embedded.cpp. Terminated by an entry with a null name.
extern const EmbeddedRecipe kEmbeddedRecipes[];

namespace {

bool parseRecipe(const std::string& name, std::string text, RecipeInfo& out) {
    try {
        const json j = json::parse(text);
        out.name = name;
        out.title = name;
        if (j.contains("recipe") && j["recipe"].is_object()) {
            const json& r = j["recipe"];
            out.title = r.value("title", name);
            out.description = r.value("description", std::string());
            out.category = r.value("category", std::string());
        }
        out.json = std::move(text);
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

std::vector<RecipeInfo> loadRecipes() {
    std::vector<RecipeInfo> list;
    for (const EmbeddedRecipe* r = kEmbeddedRecipes; r->name; ++r) {
        RecipeInfo info;
        if (parseRecipe(r->name, std::string((const char*)r->data, r->size), info)) list.push_back(std::move(info));
    }
    if (const char* dir = std::getenv("VFXTOOL_RECIPE_DIR")) {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
            if (entry.path().extension() != ".json" && entry.path().extension() != ".vfxproj") continue;
            std::ifstream in(entry.path(), std::ios::binary);
            std::stringstream ss;
            ss << in.rdbuf();
            RecipeInfo info;
            const std::string name = entry.path().stem().string();
            if (!parseRecipe(name, ss.str(), info)) continue;
            auto it = std::find_if(list.begin(), list.end(), [&](const RecipeInfo& r) { return r.name == name; });
            if (it != list.end()) *it = std::move(info);
            else list.push_back(std::move(info));
        }
    }
    std::sort(list.begin(), list.end(), [](const RecipeInfo& a, const RecipeInfo& b) { return a.name < b.name; });
    return list;
}

} // namespace

const std::vector<RecipeInfo>& Session::recipes() {
    static const std::vector<RecipeInfo> list = loadRecipes();
    return list;
}

} // namespace vfx
