#pragma once

// A literal following IN may change the meaning of an otherwise valid
// statement. Ask the host parser to apply the transform at the IN node.
// Only it knows where the operands end (casts, CASE, arithmetic, etc.).
inline Reply tick(const Input &in) {
    for (size_t i = 1; i + 1 < in.end; ++i) {
        if (in.type(i + 1) != 2 || in.key(i) != "in") continue;
        // POSITION's IN separates its arguments. The parser also handles
        // this when a statement contains both constructs.
        if (i >= 3 && in.key(i - 2) == "(" && in.key(i - 3) == "position") continue;
        return "@tick";
    }
    return {};
}
