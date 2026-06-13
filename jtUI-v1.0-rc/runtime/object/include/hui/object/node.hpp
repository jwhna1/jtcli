#pragma once

#include <memory>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace hui {

class Node {
public:
    using ChildPtr = std::unique_ptr<Node>;
    using Children = std::vector<ChildPtr>;

    Node() = default;
    virtual ~Node() = default;

    Node(const Node&) = delete;
    Node(Node&&) = delete;
    Node& operator=(const Node&) = delete;
    Node& operator=(Node&&) = delete;

    [[nodiscard]] virtual std::string_view type_name() const noexcept {
        return "Node";
    }

    [[nodiscard]] Node* parent() const noexcept {
        return parent_;
    }

    [[nodiscard]] const Children& children() const noexcept {
        return children_;
    }

    [[nodiscard]] std::size_t child_count() const noexcept {
        return children_.size();
    }

    Node& append_child(ChildPtr child) {
        if (!child) {
            throw std::invalid_argument("append_child requires a valid node");
        }

        child->parent_ = this;
        children_.push_back(std::move(child));
        on_child_added(*children_.back());
        return *children_.back();
    }

protected:
    virtual void on_child_added(Node&) {
    }

private:
    Node* parent_ {nullptr};
    Children children_ {};
};

}  // namespace hui
