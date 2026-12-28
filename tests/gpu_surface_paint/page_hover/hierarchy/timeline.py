"""Independent evaluation of received/applied input and actual presented frames."""
import math
import statistics


def evaluate(events, frames):
    reasons=[]
    if not events or not frames:
        return dict(passed=False,reasons=['missing input/presentation'],completed_requests=0,stale_completions=0)
    ids=[e['id'] for e in events]
    if len(set(ids))!=len(ids):reasons.append('duplicate event identity')
    times=[f['time_ms'] for f in frames]
    if times!=sorted(set(times)):reasons.append('presentation sequence is not strictly increasing')
    scheduled=[e['scheduled_ms'] for e in events]
    if len(scheduled)<2 or scheduled!=sorted(set(scheduled)):
        reasons.append('invalid event schedule')
        step=0
    else:step=statistics.median(b-a for a,b in zip(scheduled,scheduled[1:]))
    end=5000.
    if scheduled[-1]+step<end or step>100:reasons.append('less than 5s at 10Hz or more')
    applied=[]; max_apply_lag=0.
    for e in events:
        if e.get('applied_ms') is None:
            reasons.append('input not applied');continue
        if not e.get('valid_hit',False):reasons.append('performance sequence lost its hit')
        if not all(math.isfinite(e[k]) for k in ('scheduled_ms','posted_ms','applied_ms')):
            reasons.append('nonfinite input time');continue
        if e['posted_ms']<e['scheduled_ms'] or e['applied_ms']<e['posted_ms']:
            reasons.append('invalid input chronology')
        max_apply_lag=max(max_apply_lag,e['applied_ms']-e['scheduled_ms'])
        applied.append(e)
    if max_apply_lag>100:reasons.append('input application latency exceeded 100ms')
    if [e['applied_ms'] for e in applied]!=sorted(e['applied_ms'] for e in applied):reasons.append('inputs reordered')
    def equivalent(frame,event):
        a,b=frame.get('reference'),event.get('reference')
        return bool(a and b and a==b and all(a.get(k) for k in ('reference_id','members','boundary')))
    def matches(frame,event):
        return frame and event and frame.get('complete',False) and (frame.get('request')==event['id'] or equivalent(frame,event))
    stream=sorted([(e['applied_ms'],0,e) for e in applied]+[(f['time_ms'],1,f) for f in frames],key=lambda p:(p[0],p[1]))
    current=shown=None;gap_begin=0.;max_gap=0.;completed={};stale=0
    for at,kind,item in stream:
        if at<0:continue
        if kind==0:
            current=item
            if not matches(shown,current) and gap_begin is None:gap_begin=at
        else:
            shown=item
            if matches(shown,current):
                completed.setdefault(current['id'],dict(time=at,latency=at-current['posted_ms']))
                if gap_begin is not None:max_gap=max(max_gap,at-gap_begin);gap_begin=None
            else:
                if item.get('complete'):stale+=1
                if gap_begin is None:gap_begin=at
    if gap_begin is not None:max_gap=max(max_gap,end-gap_begin)
    updates=[sum(start<=r['time']<start+1000 for r in completed.values()) for start in range(0,5000,1000)]
    latency=max((r['latency'] for r in completed.values()),default=math.inf)
    if min(updates)<10:reasons.append('less than 10 current updates in a full second')
    if latency>100:reasons.append('complete presentation latency exceeded 100ms')
    if max_gap>200:reasons.append('current outline gap exceeded 200ms')
    return dict(passed=not reasons,reasons=sorted(set(reasons)),completed_requests=len(completed),unpresented_requests=len(events)-len(completed),
                stale_completions=stale,max_complete_latency_ms=latency,max_input_application_lag_ms=max_apply_lag,
                current_updates_per_second=updates,max_current_outline_gap_ms=max_gap,
                presented_fps=sum(0<=t<end for t in times)/5)
