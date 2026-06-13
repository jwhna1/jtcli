#include "app/deploy/recipe.hpp"

#include <mutex>
#include <vector>

namespace jtcli::deploy {

namespace internal {

// recipes/*.cpp 通过这个 register fn 注入自己的 Recipe。
// 启动一次性调用 — 在 all_recipes() 第一次被问到时跑过一遍。
std::vector<DeployRecipe>& mutable_registry() {
    static std::vector<DeployRecipe> r;
    return r;
}

void register_recipe(DeployRecipe r) {
    mutable_registry().push_back(std::move(r));
}

}  // namespace internal

// 各 recipes/*.cpp 提供的注册函数前向声明 — 避免靠静态构造顺序。
// 启动 / 第一次调用 all_recipes 时手动按顺序拉齐,顺序定 = sidebar 显示顺序。
void register_sqlite();
void register_nodejs();
void register_python311();
void register_mysql();
void register_postgresql();
void register_openclaw();
void register_hermes_agent();

namespace {

void ensure_registered() {
    static std::once_flag flag;
    std::call_once(flag, []() {
        register_sqlite();
        register_nodejs();
        register_python311();
        register_mysql();
        register_postgresql();
        register_openclaw();
        register_hermes_agent();
    });
}

}  // namespace

const std::vector<DeployRecipe>& all_recipes() {
    ensure_registered();
    return internal::mutable_registry();
}

const DeployRecipe* find_recipe(std::string_view id) {
    for (const auto& r : all_recipes()) {
        if (r.id == id) return &r;
    }
    return nullptr;
}

}  // namespace jtcli::deploy
