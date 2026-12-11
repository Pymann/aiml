#include "float_types.h"
#include "rt_libc.h"  // C library access goes through aiml::rt
#include "ascii_ctype.h"  // ASCII character classes (OC-0372)
#include "ai_runtime.h"
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <queue>
#include <algorithm>
#include <random>
#include <climits>

// ── embedding_lookup: 1 memcpy replaces dim × seek/read/push ──
extern "C" void aiml_ai_embedding_lookup(const uint8_t* flat_data, int32_t token_id,
                                          int32_t dim, float32_t* result) {
    if (token_id < 0 || flat_data == nullptr || dim <= 0) {
        aiml::rt::mem_fill(result, 0, static_cast<size_t>(dim) * sizeof(float));
        return;
    }
    const float* const src = reinterpret_cast<const float*>(&flat_data[static_cast<int64_t>(token_id) * dim * 4]);
    aiml::rt::mem_copy(result, src, dim * sizeof(float));
}

// ── embedding_update: pointer arithmetic replaces dim × seek/read/write ──
extern "C" void aiml_ai_embedding_update(uint8_t* flat_data, int32_t token_id,
                                          const float32_t* grad_data, float32_t lr, int32_t dim) {
    if (token_id < 0 || flat_data == nullptr || dim <= 0) { return; }
    float* const base = reinterpret_cast<float*>(&flat_data[static_cast<int64_t>(token_id) * dim * 4]);
    for (int32_t d = 0; d < dim; d++) {
        base[d] -= lr * grad_data[d];
    }
}

// ── dot product ──
extern "C" float32_t aiml_ai_dot(const float32_t* a, const float32_t* b, int32_t dim) {
    float32_t sum = 0.0F;
    for (int32_t d = 0; d < dim; d++) {
        sum += a[d] * b[d];
    }
    return sum;
}

// ── encode_dense: mean pooling of token embeddings ──
extern "C" void aiml_ai_encode_dense(const int32_t* token_ids, int32_t n_tokens,
                                      const uint8_t* emb_flat, int32_t dim,
                                      float32_t* result) {
    aiml::rt::mem_fill(result, 0, dim * sizeof(float));
    if (n_tokens <= 0) { return; }
    for (int32_t i = 0; i < n_tokens; i++) {
        const float* const emb = reinterpret_cast<const float*>(&emb_flat[static_cast<int64_t>(token_ids[i]) * dim * 4]);
        for (int32_t d = 0; d < dim; d++) {
            result[d] += emb[d];
        }
    }
    const float32_t inv = 1.0F / static_cast<float32_t>(n_tokens);
    for (int32_t d = 0; d < dim; d++) {
        result[d] *= inv;
    }
}

// ── encode_dense_weighted: U-shaped positional weighting ──
extern "C" void aiml_ai_encode_dense_weighted(const int32_t* token_ids, int32_t n_tokens,
                                               const uint8_t* emb_flat, int32_t dim,
                                               float32_t* result) {
    aiml::rt::mem_fill(result, 0, dim * sizeof(float));
    if (n_tokens <= 0) { return; }
    float32_t weight_sum = 0.0F;
    for (int32_t i = 0; i < n_tokens; i++) {
        const float32_t pos = static_cast<float>(i) / static_cast<float>(n_tokens);
        const float32_t w = 1.0F + 0.5F * std::fabs(2.0F * pos - 1.0F);
        const float* const emb = reinterpret_cast<const float*>(&emb_flat[static_cast<int64_t>(token_ids[i]) * dim * 4]);
        for (int32_t d = 0; d < dim; d++) {
            result[d] += emb[d] * w;
        }
        weight_sum += w;
    }
    const float32_t inv = 1.0F / weight_sum;
    for (int32_t d = 0; d < dim; d++) {
        result[d] *= inv;
    }
}

// ── triplet_loss: max(0, ||q-pos||² - ||q-neg||² + margin) ──
extern "C" float32_t aiml_ai_triplet_loss(const float32_t* q, const float32_t* pos, const float32_t* neg,
                                       float32_t margin, int32_t dim) {
    float32_t dist_pos = 0.0F;
    float32_t dist_neg = 0.0F;
    for (int32_t d = 0; d < dim; d++) {
        const float32_t dp = q[d] - pos[d];
        const float32_t dn = q[d] - neg[d];
        dist_pos += dp * dp;
        dist_neg += dn * dn;
    }
    const float32_t loss = dist_pos - dist_neg + margin;
    return loss > 0.0F ? loss : 0.0F;
}

// ── triplet_grad: gradient w.r.t. query embedding ──
// grad_q[d] = 2*(q[d]-pos[d]) - 2*(q[d]-neg[d]) = 2*(neg[d]-pos[d]) when loss > 0
extern "C" void aiml_ai_triplet_grad(const float32_t* q, const float32_t* pos, const float32_t* neg,
                                      float32_t margin, int32_t dim, float32_t* grad_out) {
    // Check if loss > 0 first
    float32_t dist_pos = 0.0F;
    float32_t dist_neg = 0.0F;
    for (int32_t d = 0; d < dim; d++) {
        const float32_t dp = q[d] - pos[d];
        const float32_t dn = q[d] - neg[d];
        dist_pos += dp * dp;
        dist_neg += dn * dn;
    }
    const float32_t loss = dist_pos - dist_neg + margin;
    if (loss <= 0.0F) {
        aiml::rt::mem_fill(grad_out, 0, dim * sizeof(float));
        return;
    }
    for (int32_t d = 0; d < dim; d++) {
        grad_out[d] = 2.0F * (neg[d] - pos[d]);
    }
}

// ── sample_logits: temperature-scaled top-k sampling from tensor ──
// tensor_ptr: opaque AimlTensor* (reads .data and .size)
// Returns sampled token index.
namespace {
struct AimlTensorView { float32_t* data; int32_t* shape; int32_t ndim; int32_t size; };
}  // namespace

extern "C" int32_t aiml_ai_sample_logits(void* tensor_ptr, float32_t temperature, int32_t top_k) {
    // Thread-local RNG — reproducible per-thread, no shared state
    static thread_local std::mt19937 rng(std::random_device{}());
    static thread_local std::uniform_real_distribution<float> dist(0.0F, 1.0F);

    auto* const t = static_cast<AimlTensorView*>(tensor_ptr);
    if (t == nullptr || t->data == nullptr) { return 0; }
    const float32_t* logits = t->data;
    const int32_t vocab_size = t->size;
    if (vocab_size <= 0) { return 0; }
    if (top_k <= 0 || top_k > vocab_size) { top_k = vocab_size; }

    // Build index array sorted by logit value (descending)
    std::vector<int32_t> indices(vocab_size);
    for (int32_t i = 0; i < vocab_size; i++) { indices[i] = i; }
    std::partial_sort(indices.begin(), indices.begin() + top_k, indices.end(),
        [&](int32_t a, int32_t b) { return logits[a] > logits[b]; });

    // Clamp temperature — must be positive; ≤0 collapses to argmax
    if (temperature <= 0.0F) { return indices[0]; }

    // Temperature-scaled softmax over top-k
    const float32_t max_val = logits[indices[0]];
    std::vector<float> probs(top_k);
    float32_t sum = 0.0F;
    for (int32_t i = 0; i < top_k; i++) {
        probs[i] = std::exp((logits[indices[i]] - max_val) / temperature);
        sum += probs[i];
    }
    // Guard: NaN/Inf sum → argmax fallback
    if (!std::isfinite(sum) || sum <= 0.0F) { return indices[0]; }
    for (int32_t i = 0; i < top_k; i++) {
        probs[i] /= sum;
        if (!std::isfinite(probs[i])) { return indices[0]; }
    }

    // Weighted random sample via thread-local mt19937
    const float32_t r = dist(rng);
    float32_t cumulative = 0.0F;
    for (int32_t i = 0; i < top_k; i++) {
        cumulative += probs[i];
        if (r <= cumulative) { return indices[i]; }
    }
    return indices[top_k - 1];
}

// ════════════════════════════════════════════════════════════════════
// BPE Training — SentencePiece-style incremental merge algorithm
// ════════════════════════════════════════════════════════════════════

namespace {

// Pack two 32-bit token IDs into one 64-bit key for the pair map
inline uint64_t packPair(int32_t a, int32_t b) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(a)) << 32) |
            static_cast<uint64_t>(static_cast<uint32_t>(b));
}

struct BpeWord {
    std::vector<int32_t> tokens;  // Current token ID sequence for this word
    int32_t freq;                 // How often this word appears in corpus
};

} // anon namespace

extern "C" AimlBpeMergeResult* aiml_bpe_train_merges(const char** texts, int32_t n_texts,
                                                      int32_t max_merges) {
    auto* const result = static_cast<AimlBpeMergeResult*>(aiml::rt::mem_alloc_zeroed(1, sizeof(AimlBpeMergeResult)));

    // 1. Split all texts into words, count word frequencies
    std::unordered_map<std::string, int32_t> wordFreq;
    for (int32_t i = 0; i < n_texts; i++) {
        if (texts[i] == nullptr) { continue; }
        std::string text(texts[i]);
        // Lowercase
        for (auto& c : text) { c = aiml::ascii_tolower(static_cast<unsigned char>(c)); }
        // Split on whitespace
        size_t pos = 0;
        while (pos < text.size()) {
            while (pos < text.size() && aiml::ascii_isspace(static_cast<unsigned char>(text[pos])) != 0) { pos++; }
            const size_t start = pos;
            while (pos < text.size() && aiml::ascii_isspace(static_cast<unsigned char>(text[pos])) == 0) { pos++; }
            if (pos > start) {
                std::string word = text.substr(start, pos - start);
                if (word.size() <= 48) {
                    wordFreq[word]++;
                }
            }
        }
    }

    if (wordFreq.empty()) { return result; }

    // 2. Build vocabulary: each unique character gets an ID
    std::unordered_map<std::string, int32_t> vocab;
    auto ensureToken = [&](const std::string& tok) -> int32_t {
        auto it = vocab.find(tok);
        if (it != vocab.end()) { return it->second; }
        int32_t id = static_cast<int32_t>(vocab.size());
        vocab[tok] = id;
        return id;
    };

    // Reverse map for output
    std::vector<std::string> idToToken;
    auto ensureTokenFull = [&](const std::string& tok) -> int32_t {
        auto it = vocab.find(tok);
        if (it != vocab.end()) { return it->second; }
        int32_t id = static_cast<int32_t>(vocab.size());
        vocab[tok] = id;
        if (idToToken.size() <= static_cast<size_t>(id)) {
            idToToken.resize(id + 1);
        }
        idToToken[id] = tok;
        return id;
    };

    // 3. Initialize: split each word into characters
    std::vector<BpeWord> words;
    words.reserve(wordFreq.size());
    for (auto& [w, freq] : wordFreq) {
        BpeWord bw;
        bw.freq = freq;
        for (size_t i = 0; i < w.size(); i++) {
            std::string ch(1, w[i]);
            bw.tokens.push_back(ensureTokenFull(ch));
        }
        words.push_back(std::move(bw));
    }

    // 4. Count all adjacent pairs
    std::unordered_map<uint64_t, int64_t> pairCounts;
    for (auto& bw : words) {
        for (size_t j = 0; j + 1 < bw.tokens.size(); j++) {
            pairCounts[packPair(bw.tokens[j], bw.tokens[j + 1])] += bw.freq;
        }
    }

    // 5. Iterative merge
    std::vector<std::pair<std::string, std::string>> merges;
    merges.reserve(max_merges);

    for (int32_t m = 0; m < max_merges; m++) {
        // Find best pair
        uint64_t bestPair = 0;
        int64_t bestCount = 1;  // Minimum 2 occurrences required
        for (auto& [pair, count] : pairCounts) {
            if (count > bestCount) {
                bestCount = count;
                bestPair = pair;
            }
        }
        if (bestCount <= 1) { break; }  // No more useful merges

        const int32_t leftId  = static_cast<int32_t>(bestPair >> 32);
        const int32_t rightId = static_cast<int32_t>(bestPair & 0xFFFFFFFFU);

        // Ensure id→token mapping is complete
        if (idToToken.size() <= static_cast<size_t>(std::max(leftId, rightId))) {
            idToToken.resize(std::max(leftId, rightId) + 1);
        }

        std::string leftTok  = idToToken[leftId];
        std::string rightTok = idToToken[rightId];
        std::string merged   = leftTok + rightTok;
        const int32_t mergedId     = ensureTokenFull(merged);

        merges.push_back({leftTok, rightTok});

        // Remove the merged pair count
        pairCounts.erase(bestPair);

        // Update all words containing this pair
        for (auto& bw : words) {
            for (size_t j = 0; j + 1 < bw.tokens.size(); ) {
                if (bw.tokens[j] == leftId && bw.tokens[j + 1] == rightId) {
                    // Decrement old neighbor pairs
                    if (j > 0) {
                        const uint64_t oldLeft = packPair(bw.tokens[j - 1], leftId);
                        pairCounts[oldLeft] -= bw.freq;
                        if (pairCounts[oldLeft] <= 0) { pairCounts.erase(oldLeft); }
                    }
                    if (j + 2 < bw.tokens.size()) {
                        const uint64_t oldRight = packPair(rightId, bw.tokens[j + 2]);
                        pairCounts[oldRight] -= bw.freq;
                        if (pairCounts[oldRight] <= 0) { pairCounts.erase(oldRight); }
                    }

                    // Merge: replace tokens[j..j+1] with mergedId
                    bw.tokens[j] = mergedId;
                    bw.tokens.erase(bw.tokens.begin() + j + 1);

                    // Increment new neighbor pairs
                    if (j > 0) {
                        const uint64_t newLeft = packPair(bw.tokens[j - 1], mergedId);
                        pairCounts[newLeft] += bw.freq;
                    }
                    if (j + 1 < bw.tokens.size()) {
                        const uint64_t newRight = packPair(mergedId, bw.tokens[j + 1]);
                        pairCounts[newRight] += bw.freq;
                    }
                    // Don't increment j — check if the merged token forms a new pair at same position
                } else {
                    j++;
                }
            }
        }
    }

    // 6. Build result
    result->count = static_cast<int32_t>(merges.size());
    if (result->count > 0) {
        result->left  = static_cast<char**>(aiml::rt::mem_alloc(result->count * sizeof(char*)));
        result->right = static_cast<char**>(aiml::rt::mem_alloc(result->count * sizeof(char*)));
        for (int32_t i = 0; i < result->count; i++) {
            result->left[i]  = aiml::rt::str_duplicate(merges[i].first.c_str());
            result->right[i] = aiml::rt::str_duplicate(merges[i].second.c_str());
        }
    }

    return result;
}

extern "C" void aiml_bpe_merge_result_free(AimlBpeMergeResult* r) {
    if (r == nullptr) { return; }
    for (int32_t i = 0; i < r->count; i++) {
        aiml::rt::mem_release(r->left[i]);
        aiml::rt::mem_release(r->right[i]);
    }
    aiml::rt::mem_release(r->left);
    aiml::rt::mem_release(r->right);
    aiml::rt::mem_release(r);
}
