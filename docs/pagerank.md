# PageRank Design

## 1. Storage format

### 1.1 - Cleaning data

- Subset full-en, and map every single docid to range [0,n). Alternatively, we can refractor, separating the dense mapping with tokenization, and make the dense mapping shared across every single component (since it is somewhat universal).

- First, we need to validate full-en set graph.
    - We need to prune dangling links (links from an existing document that points to another doc which doesn't exist in the database). We can either do this by mmap binary search, or keeping everything in memory (though mmapping seems better since we can leverage the already existing infrastructure at the expense of lower asymtotic time per query)
    - Check for any duplicate outgoing edges in a certain node, and delete such duplicate outgoing edges (a reference only counts once).
    - Save two vectors: No of outdegrees for a single node, and the list of edges (u,v), where there is an edge from u -> v. Save each info as a 32 bit integer (outdegree vectors can be saved for less, make sure to measure).
    - Note for saving order impl details. We can have the order of nodes for outdegs be the same as the order for dense mapping. Question: is dense mapping arbitrarily ordered or according to ascending raw id? We have to consider how to save the information. (potentially, create a huge vector in-memory to accumulate according to mapped-id, and then dump the vector into disk). For the adj list, consider if you want to save in arbitrary order to avoid a sort sequence, or sorted order for cache locality when doing the power method. 

### 1.2 - Power method

We will have a global accumulator term alpha (a double), where we store terms that is additive to every single nodes. This includes:
- 1: The contribution from the damping factor for random search
- 2: The contribution from dangling nodes, where its score is uniformly distributed to every other nodes.

We will have a vector score, where we simply store "score" vector for every single nodes, NOT ACCOUNTING FOR GLOBAL ACUMMULATOR ALPHA. That is, this score simply includes contribution from true reference links, and not one from uniformed random walk from damping factor, as well as dangling node fix. This will be stored as array/vector of double.

For every iteration, first, iterate through n nodes, and compute next alpha iteration. Then, iterate through the adj list to compute score for next iteration. Time complexity should just be O(n+m).

Then, simply save the computed score as dense vector of float32 in similar order for lookup.

### 1.3 - PageRank score storage and lookup

I think, we can simply store a flat array on disk, mmaping at lookup, and lookup should just be constant time. We also have an option to load everything into memory (and it should cost around 1GB), but I think it should be best with mmap (mmap too strong).

### 1.4 - Hyper param:
- 0.5 for damping factor (as per citerank)
- 27 iterations (to get error less than 1e-8)

### 1.5 - Future consideration
We can have a citerank-esque approach for accounting for time bias (I haven't read the paper. This would take a while).
