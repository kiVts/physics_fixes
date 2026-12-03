#pragma once
#include "train_auto_shadow.h"
#include <algorithm>
#include <cmath>
#include <vector>
#include <numeric>
#include <functional>
#include <utility>
namespace train_adaptive_shadow {
struct Group {std::vector<double> ms,cost; bool eligible=true;};
struct Task {double ms,cost;};
struct Plan {bool valid=false; double original=0, predicted=0; size_t extra=0, search_evals=0; std::vector<std::vector<size_t>> ends; std::vector<double> loads;};
inline std::vector<double> schedule(std::vector<Task> tasks,size_t workers) {
    std::stable_sort(tasks.begin(),tasks.end(),[](const Task& a,const Task& b){return a.cost>b.cost;});
    std::vector<double> loads(workers,0.0);
    for (auto t:tasks) *std::min_element(loads.begin(),loads.end())+=t.ms;
    std::sort(loads.begin(),loads.end(),std::greater<double>());
    return loads;
}
inline Plan plan(const std::vector<Group>& groups,size_t workers,double budget=4.0,
                 double min_gain=0.10,double extra_ms=0.05,bool search=false) {
    Plan out;
    if (groups.empty() || groups.size()>1024 || workers<1 || workers>64 ||
        !std::isfinite(budget) || budget<=0 || !std::isfinite(min_gain) || min_gain<0 || !std::isfinite(extra_ms) || extra_ms<0) return out;
    struct Option {std::vector<size_t> ends; std::vector<Task> tasks;};
    std::vector<std::vector<Option>> options(groups.size());
    std::vector<std::pair<double,size_t>> eligible;
    size_t count=0;
    for(size_t i=0;i<groups.size();++i) {
        const auto& g=groups[i];
        if(g.ms.empty() || g.ms.size()!=g.cost.size() || (count+=g.ms.size())>8192) return out;
        double total=0,cost=0;
        for(size_t j=0;j<g.ms.size();++j) {
            if(!std::isfinite(g.ms[j]) || g.ms[j]<=0 || !std::isfinite(g.cost[j]) || g.cost[j]<0) return out;
            total+=g.ms[j];cost+=g.cost[j];
        }
        if(!std::isfinite(total) || !std::isfinite(cost)) return out;
        options[i].push_back({{g.ms.size()},{{total,cost}}});
        if(g.eligible && g.ms.size()>=2 && g.ms.size()<=256 && total>=2) eligible.push_back({total,i});
    }
    std::sort(eligible.begin(),eligible.end(),[](auto a,auto b){return a.first==b.first?a.second<b.second:a.first>b.first;});
    if(eligible.size()>16) eligible.resize(16);
    for(auto e:eligible) {
        auto i=e.second;const auto& g=groups[i];
        const auto partitions=train_auto_shadow::partitions(g.ms,std::min(g.ms.size(),workers));
        for(size_t k=2;k<partitions.size();++k) {
            const auto& ends=partitions[k];
            if(ends.size()!=k) break;
            Option opt;opt.ends=ends;size_t start=0;
            for(auto end:ends) {
                Task t{extra_ms,0};
                for(size_t j=start;j<end;++j) {t.ms+=g.ms[j];t.cost+=g.cost[j];}
                opt.tasks.push_back(t);start=end;
            }
            options[i].push_back(std::move(opt));
        }
    }
    std::vector<size_t> selected(groups.size(),0);
    auto evaluate=[&](){std::vector<Task> tasks;for(size_t i=0;i<groups.size();++i) {
        const auto& ts=options[i][selected[i]].tasks;tasks.insert(tasks.end(),ts.begin(),ts.end());
    }return schedule(std::move(tasks),workers);};
    auto loads=evaluate();out.original=loads.front();
    // Evaluate all candidate next increments. No change unless modeled wall time improves.
    const size_t max_extra=workers-1;
    while(out.extra<max_extra && loads.front()>budget) {
        size_t best=groups.size(), best_delta=0;auto best_loads=loads;
        size_t active_chunks=0;
        for(size_t j=0;j<selected.size();++j) if(selected[j]) active_chunks+=selected[j]+1;
        for(auto e:eligible) {
            const size_t i=e.second,old=selected[i];
            for(size_t next=old+1;next<options[i].size();++next) {
                const size_t delta=next-old;
                if(out.extra+delta>max_extra || active_chunks+delta+(old?0:1)>workers) break;
                selected[i]=next;auto proposed=evaluate();selected[i]=old;
                if(proposed.front()+min_gain>=loads.front()) continue;
                const bool meets=proposed.front()<=budget;
                const bool best_meets=best!=groups.size() && best_loads.front()<=budget;
                if(best==groups.size() || (meets && !best_meets) ||
                    (meets && best_meets && (delta<best_delta || (delta==best_delta && proposed<best_loads))) ||
                    (!meets && !best_meets && (proposed.front()<best_loads.front()-1e-9 ||
                    (std::abs(proposed.front()-best_loads.front())<1e-9 && delta<best_delta)))) {
                    best=i;best_delta=delta;best_loads=std::move(proposed);
                }
            }
        }
        if(best==groups.size()) break;
        selected[best]+=best_delta;out.extra+=best_delta;loads=std::move(best_loads);
    }
    // Additional bounded search over combinations of the eight heaviest eligible groups.
    // Retain the greedy solution as a fallback. Allow coordinated changes that cross
    // a plateau, without scheduling any experimental batch merely to measure it.
    if(search && workers>1 && out.original>budget) {
        auto best=selected;auto best_loads=loads;size_t best_extra=out.extra;
        std::fill(selected.begin(),selected.end(),0);
        constexpr size_t limit=256;
        const size_t n=std::min<size_t>(eligible.size(),8);
        auto visit=[&](auto&& self,size_t start,size_t used,size_t extra)->void {
            for(size_t j=start;j<n && out.search_evals<limit;++j) {
                const size_t i=eligible[j].second;
                for(size_t k=1;k<options[i].size() && out.search_evals<limit;++k) {
                    if(used+k+1>workers || extra+k>max_extra) break;
                    selected[i]=k;
                    auto v=evaluate();++out.search_evals;
                    const bool meets=v.front()<=budget, best_meets=best_loads.front()<=budget;
                    const bool worthwhile=out.original-v.front()>=min_gain;
                    if(worthwhile && ((meets && !best_meets) ||
                        (meets && best_meets && (extra+k<best_extra || (extra+k==best_extra && v<best_loads))) ||
                        (!meets && !best_meets && v.front()+1e-9<best_loads.front()))) {
                        best=selected;best_loads=v;best_extra=extra+k;
                    }
                    if(!meets) self(self,j+1,used+k+1,extra+k);
                    selected[i]=0;
                }
            }
        };
        visit(visit,0,0,0);
        selected=std::move(best);loads=std::move(best_loads);out.extra=best_extra;
    }
    for(size_t i=0;i<groups.size();++i) out.ends.push_back(options[i][selected[i]].ends);
    out.loads=loads;out.predicted=loads.front();out.valid=true;return out;
}
}
