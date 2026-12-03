#pragma once
#include <algorithm>
#include <cmath>
#include <limits>
#include <vector>
#include <cstddef>
namespace train_auto_shadow {
inline std::vector<std::vector<std::size_t>> partitions(const std::vector<double>& weights, std::size_t k) {
    const std::size_t n=weights.size();
    if (!k || k>n || n>256) return {};
    std::vector<double> prefix(n+1,0.0);
    for (std::size_t i=0;i<n;++i) {
        if (!std::isfinite(weights[i]) || weights[i]<=0) return {};
        prefix[i+1]=prefix[i]+weights[i];
        if (!std::isfinite(prefix[i+1])) return {};
    }
    const double inf=std::numeric_limits<double>::infinity();
    std::vector<std::vector<double>> dp(k+1,std::vector<double>(n+1,inf));
    std::vector<std::vector<std::size_t>> prev(k+1,std::vector<std::size_t>(n+1,0));
    dp[0][0]=0.0;
    for (std::size_t g=1;g<=k;++g)
        for (std::size_t i=g;i<=n;++i)
            for (std::size_t j=g-1;j<i;++j) {
                const double score=std::max(dp[g-1][j],prefix[i]-prefix[j]);
                if (score<dp[g][i]) {dp[g][i]=score;prev[g][i]=j;}
            }
    std::vector<std::vector<std::size_t>> result(k+1);
    for (std::size_t count=1;count<=k;++count) {
        auto& ends=result[count];ends.resize(count);
        std::size_t i=n;
        for (std::size_t g=count;g>0;--g) {ends[g-1]=i;i=prev[g][i];}
    }
    return result;
}
}
