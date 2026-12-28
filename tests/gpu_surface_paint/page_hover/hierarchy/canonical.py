"""Bounded canonical Page extraction for the hierarchy feasibility experiment."""


def canonicalize(fixture, node_budget=100000):
    # This small CPU feasibility implementation never mutates the input and
    # budgets both expansion and serialization (aliases cannot amplify for free).
    from copy import deepcopy
    pages = fixture['pages']
    active, memo = set(), {}
    visits = 0

    def spend():
        nonlocal visits
        visits += 1
        if visits > node_budget:
            raise ValueError('canonical node budget')

    def decode(node, depth):
        spend()
        if len(node) != 4 or depth > 31:
            raise ValueError('node/depth')
        state, kind, slot, generation = node
        if kind & 7 == 1:
            if not 0 <= state <= 64:
                raise ValueError('material state')
            return state
        if kind & 7 != 3 or not 0 <= slot < len(pages):
            raise ValueError('missing page')
        page = pages[slot]
        if len(page) != 20 or page[17] != generation or page[18] & 7 != 3:
            raise ValueError('page generation')
        identity = (slot, generation, depth)
        if slot in active:
            raise ValueError('page cycle')
        if identity in memo:
            return memo[identity]
        active.add(slot)
        children = tuple(decode(page[c*4:c*4+4], depth+1) for c in range(4))
        active.remove(slot)
        value = children[0] if isinstance(children[0], int) and all(
            c == children[0] for c in children) else children
        memo[identity] = value
        return value

    trees = [decode(root, 0) for root in fixture['roots']]
    result = {k: deepcopy(v) for k, v in fixture.items() if k not in ('roots', 'pages')}
    result['pages'] = []

    def encode(tree):
        spend()
        if isinstance(tree, int):
            return [tree, 1, 0xffffffff, 0]
        slot = len(result['pages'])
        result['pages'].append(None)
        children = [encode(c) for c in tree]
        result['pages'][slot] = [v for child in children for v in child] + [0, 1, 3, 0]
        return [0, 3, slot, 1]

    result['roots'] = [encode(t) for t in trees]
    return result
