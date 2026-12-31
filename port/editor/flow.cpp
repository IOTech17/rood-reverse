// Flow chart layout: rows by the longest way from the start, long edges
// through empty places of the rows they pass, rows ordered by their
// neighbours' middles so that few lines cross.

#include "editor_internal.h"

#include <algorithm>

namespace ed {

namespace {

struct Node {
    int box; // -1: a place an edge passes through
    int row;
    float w, x, middle;
    std::vector<int> up, down;
};

float mean(const std::vector<Node>& nodes, const std::vector<int>& of, float none)
{
    float sum = 0;
    for (int i : of) {
        sum += nodes[i].x + nodes[i].w / 2;
    }
    return of.empty() ? none : sum / of.size();
}

} // namespace

ImVec2 flow_layout(std::vector<FlowBox>& boxes, std::vector<FlowEdge>& edges, float gap)
{
    std::vector<Node> nodes;
    for (int i = 0; i < (int)boxes.size(); ++i) {
        nodes.push_back({ i, 0, boxes[i].size.x, 0, 0, {}, {} });
    }
    // Edges to later boxes only go down: in the boxes' order every row is final.
    for (int i = 0; i < (int)boxes.size(); ++i) {
        for (const FlowEdge& e : edges) {
            if (e.from == i && e.to > i) {
                nodes[e.to].row = SDL_max(nodes[e.to].row, nodes[i].row + 1);
            }
        }
    }
    std::vector<std::vector<int>> path(edges.size()); // the nodes an edge passes
    int last = 0;
    for (size_t k = 0; k < edges.size(); ++k) {
        const FlowEdge& e = edges[k];
        if (e.to <= e.from) {
            continue;
        }
        int at = e.from;
        path[k].push_back(at);
        for (int row = nodes[e.from].row + 1; row <= nodes[e.to].row; ++row) {
            int next = e.to;
            if (row < nodes[e.to].row) {
                next = (int)nodes.size();
                nodes.push_back({ -1, row, gap / 2, 0, 0, {}, {} });
            }
            nodes[at].down.push_back(next);
            nodes[next].up.push_back(at);
            path[k].push_back(next);
            at = next;
        }
    }
    for (const Node& n : nodes) {
        last = SDL_max(last, n.row);
    }
    std::vector<std::vector<int>> rows(last + 1);
    for (int i = 0; i < (int)nodes.size(); ++i) {
        rows[nodes[i].row].push_back(i);
    }

    // Order and places: each row under (then over) the middle of its neighbours.
    for (int turn = 0; turn < 12; ++turn) {
        bool down = turn % 2 == 0, sort = turn < 8;
        for (int k = 0; k <= last; ++k) {
            std::vector<int>& row = rows[down ? k : last - k];
            for (int i : row) {
                nodes[i].middle = mean(nodes, down ? nodes[i].up : nodes[i].down, nodes[i].x + nodes[i].w / 2);
            }
            if (sort) {
                std::stable_sort(row.begin(), row.end(), [&](int a, int b) { return nodes[a].middle < nodes[b].middle; });
            }
            // Pushed apart from the left and from the right: the mean of both keeps them centred.
            std::vector<float> left(row.size()), right(row.size());
            for (size_t i = 0; i < row.size(); ++i) {
                const Node& n = nodes[row[i]];
                left[i] = n.middle - n.w / 2;
                if (i > 0) {
                    left[i] = SDL_max(left[i], left[i - 1] + nodes[row[i - 1]].w + gap);
                }
            }
            for (size_t i = row.size(); i-- > 0;) {
                const Node& n = nodes[row[i]];
                right[i] = n.middle - n.w / 2;
                if (i + 1 < row.size()) {
                    right[i] = SDL_min(right[i], right[i + 1] - n.w - gap);
                }
            }
            for (size_t i = 0; i < row.size(); ++i) {
                nodes[row[i]].x = (left[i] + right[i]) / 2;
            }
        }
    }

    float least = 0, most = 0;
    for (size_t i = 0; i < nodes.size(); ++i) {
        least = i == 0 ? nodes[i].x : SDL_min(least, nodes[i].x);
        most = i == 0 ? nodes[i].x + nodes[i].w : SDL_max(most, nodes[i].x + nodes[i].w);
    }
    std::vector<float> top(last + 2, 0.0f), height(last + 1, 0.0f);
    for (const Node& n : nodes) {
        if (n.box >= 0) {
            height[n.row] = SDL_max(height[n.row], boxes[n.box].size.y);
        }
    }
    float space = gap * 1.6f;
    for (int r = 0; r <= last; ++r) {
        top[r + 1] = top[r] + height[r] + space;
    }
    for (const Node& n : nodes) {
        if (n.box >= 0) {
            boxes[n.box].at = ImVec2(n.x - least, top[n.row]);
        }
    }

    // Lines leave a box side by side, in the order of the places they go to.
    float lane = most - least;
    for (size_t k = 0; k < edges.size(); ++k) {
        FlowEdge& e = edges[k];
        e.line.clear();
        bool back = e.to <= e.from;
        auto goal = [&](size_t j) {
            return edges[j].to <= edges[j].from ? 1e9f : nodes[path[j][1]].x + nodes[path[j][1]].w / 2;
        };
        int out = 0, before = 0;
        for (size_t j = 0; j < edges.size(); ++j) {
            if (edges[j].from == e.from) {
                ++out;
                before += goal(j) < goal(k) || (goal(j) == goal(k) && j < k);
            }
        }
        const FlowBox &a = boxes[e.from], &b = boxes[e.to];
        float below = a.at.y + a.size.y;
        e.line.push_back(ImVec2(a.at.x + a.size.x * (before + 1) / (out + 1), below));
        if (back) {
            lane += gap / 2;
            float turnY = top[nodes[e.from].row] + height[nodes[e.from].row] + space * 0.3f;
            float overY = b.at.y - space * 0.3f, x = b.at.x + b.size.x * 0.75f;
            e.line.push_back(ImVec2(e.line[0].x, turnY));
            e.line.push_back(ImVec2(lane, turnY));
            e.line.push_back(ImVec2(lane, overY));
            e.line.push_back(ImVec2(x, overY));
            e.line.push_back(ImVec2(x, b.at.y));
            continue;
        }
        // Straight down to the end of the row first: a lower box beside this one is not crossed.
        e.line.push_back(ImVec2(e.line[0].x, top[nodes[e.from].row] + height[nodes[e.from].row]));
        for (size_t i = 1; i + 1 < path[k].size(); ++i) {
            const Node& n = nodes[path[k][i]];
            float x = n.x - least + n.w / 2;
            e.line.push_back(ImVec2(x, top[n.row]));
            e.line.push_back(ImVec2(x, top[n.row] + height[n.row]));
        }
        e.line.push_back(ImVec2(b.at.x + b.size.x / 2, b.at.y));
    }
    return ImVec2(lane, top[last] + height[last]);
}

} // namespace ed
