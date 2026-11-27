#include "core/Config.h"
#include "core/Logger.h"
#include "core/YdSession.h"
#include "ydApi.h"
#include "ydError.h"
#include <cmath>
#include <cfloat>
#include <iostream>

using namespace ydtest;

namespace {
MonitorThresholds loadThresholds(const Config& c){
    return {
        std::max(0,c.getInt("Threshold.OrderCount",0)),
        std::max(0,c.getInt("Threshold.CancelCount",0)),
        std::max(0,c.getInt("Threshold.DuplicateCount",0)),
        std::max(0,c.getInt("Threshold.FillCount",0)),
        std::max(0,c.getInt("Threshold.OrderPerWindow",0)),
        std::max(0,c.getInt("Threshold.CancelPerWindow",0)),
        std::max(0,c.getInt("Threshold.WindowPeriodMs",0)),
        c.getBool("Threshold.PopupEnabled",false)
    };
}
bool usablePrice(double v){ return std::isfinite(v) && v != DBL_MAX && v != -DBL_MAX && v > 0; }
std::string num(double v){
    if(!std::isfinite(v) || v==DBL_MAX || v==-DBL_MAX) return "N/A";
    std::ostringstream o; o << std::fixed << std::setprecision(8) << v;
    auto t = o.str(); while(t.size()>1 && t.back()=='0') t.pop_back();
    if(!t.empty() && t.back()=='.') t.pop_back();
    return t;
}
bool terminal(const YDOrder& o){ return o.OrderStatus==YD_OS_Canceled || o.OrderStatus==YD_OS_AllTraded || o.OrderStatus==YD_OS_Rejected; }
int closeOffset(const YDInstrument* i){ return i && i->m_pExchange && i->m_pExchange->UseTodayPosition ? YD_OF_CloseToday : YD_OF_Close; }
const char* stName(int s){ switch(s){case YD_OS_Accepted:return "ACCEPTED";case YD_OS_Queuing:return "QUEUING";case YD_OS_Canceled:return "CANCELED";case YD_OS_AllTraded:return "ALL_TRADED";case YD_OS_Rejected:return "REJECTED";default:return "UNKNOWN";} }
const char* dirName(int d){ return d==YD_D_Buy?"BUY":"SELL"; }
const char* offName(int o){ switch(o){case YD_OF_Open:return "OPEN";case YD_OF_Close:return "CLOSE";case YD_OF_CloseToday:return "CLOSE_TODAY";default:return "?";} }

bool ready(YdSession& s, int t){
    if(!s.start()){ std::cerr<<"ERROR: start failed"<<std::endl; return false; }
    if(!s.waitConnected(t)){ std::cerr<<"ERROR: trade connection timeout"<<std::endl; return false; }
    if(!s.waitLogin(t) || s.loginError()!=0){ std::cerr<<"ERROR: login failed errorNo="<<s.loginError()<<std::endl; return false; }
    if(!s.waitInit(t)){ std::cerr<<"ERROR: notifyFinishInit timeout (no static data)"<<std::endl; return false; }
    if(!s.waitCaughtUp(t)){ std::cerr<<"ERROR: notifyCaughtUp timeout"<<std::endl; return false; }
    return true;
}

bool getMarket(YdSession& s, const YDInstrument* inst, int t, YDMarketData& md){
    if(!inst) return false;
    if(!s.subscribe(inst)) return false;
    return s.waitMarketData(inst->InstrumentRef, t, md);
}

// Ask price for an immediate fill (buy); Bid price for an immediate fill (sell).
bool fillPrice(YdSession& s, const YDInstrument* inst, int t, bool buy, double& out){
    YDMarketData md{};
    if(!getMarket(s, inst, t, md)) return false;
    const double p = buy ? md.AskPrice : md.BidPrice;
    if(!usablePrice(p)) return false;
    out = p;
    return true;
}

void printUsage(){
    std::cout
      << "Usage: yd_trade.exe --test <cmd> [--instrument <id>] [--volume N] [--price P]\n"
      << "                    [--direction buy|sell] [--offset open|close|closetoday]\n"
      << "                    [--duplicate N] [--allow-position] --live\n"
      << "                    --yd-config <yd-config> --accounts <csv>\n\n"
      << "Subcommands (CTP-aligned):\n"
      << "  read-only             query account funds + positions (no order)\n"
      << "  buy-long              buy open N lots, keep position (no zero-position gate)\n"
      << "  sell-close            sell close N lots (no zero-position gate)\n"
      << "  buy-long-sell-close   buy open then sell close (round trip to flat)\n"
      << "  buy-long-cancel       place N passive buy orders (offset by 1 tick) then cancel each\n"
      << "  manual-order          place one order with explicit direction/offset/price/volume\n"
      << "  fund-position         fund+position snapshot, buy N, snapshot, print delta\n"
      << "  reconnect             disconnect/reconnect monitoring\n";
}
}

int main(int argc, char** argv){
    try{
        auto o = parseArgs(argc, argv);
        if(o.test.empty()){ printUsage(); return 0; }

        const auto accounts = loadAccountsCsv(o.accounts);
        if(accounts.empty()){ std::cerr<<"ERROR: no accounts in "<<o.accounts<<std::endl; return 2; }
        const Account& acc = accounts.front();

        Config cfg;
        cfg.load(o.testConfig);
        const MonitorThresholds thr = loadThresholds(cfg);

        Logger log(std::filesystem::path(o.outputRoot)/"yd_trade.log");
        const int t = 120;
        const int at = 30;

        if(o.test=="read-only"){
            YdSession s(o.ydConfig, acc.username, acc.password, log, true, thr, false);
            if(!ready(s, t)) return 1;
            auto* api = s.extendedApi();
            const YDAccount* a = api ? api->getMyAccount() : nullptr;
            const YDExtendedAccount* ext = api ? api->getExtendedAccount(a) : nullptr;
            std::cout << "=== FUND ===" << std::endl;
            if(ext) std::cout << "balance=" << num(ext->Balance) << " available=" << num(ext->Available)
                              << " margin=" << num(ext->Margin) << " closeProfit=" << num(ext->CloseProfit)
                              << " positionProfit=" << num(ext->PositionProfit) << std::endl;
            std::cout << "=== POSITIONS ===" << std::endl;
            if(api && a){
                YDExtendedPositionFilter f{}; f.PositionDate=-1; f.PositionDirection=-1; f.HedgeFlag=-1; f.pAccount=a;
                struct D{ void operator()(YDQueryResult<YDExtendedPosition>* v)const{ if(v)v->destroy(); } };
                std::unique_ptr<YDQueryResult<YDExtendedPosition>,D> ps(api->findExtendedPositions(&f));
                int n=0;
                if(ps){ for(int i=0;i<ps->getCount();++i){ const YDExtendedPosition* p=ps->get(i);
                    if(p && p->Position>0 && p->getAccount()==a){ ++n; std::cout << p->getInstrument()->InstrumentID
                        << " dir=" << (p->PositionDirection==YD_PD_Long?"LONG":"SHORT")
                        << " date=" << (p->PositionDate==YD_PSD_Today?"TODAY":"HISTORY") << " pos=" << p->Position << std::endl; } } }
                if(n==0) std::cout << "(no positions)" << std::endl;
            }
            return 0;
        }

        if(o.test=="reconnect"){
            YdSession s(o.ydConfig, acc.username, acc.password, log, false, thr, false);
            if(!ready(s, t)) return 1;
            std::uint64_t g=0;
            if(!s.disconnectNow(g)){ std::cerr<<"ERROR: disconnect failed"<<std::endl; return 1; }
            std::cout << "disconnected, waiting reconnect..." << std::endl;
            if(!s.waitTradeConnectedAfter(g, t)){ std::cerr<<"ERROR: reconnect timeout"<<std::endl; return 1; }
            std::cout << "reconnected" << std::endl;
            return 0;
        }

        if(o.instrument.empty()){ std::cerr<<"ERROR: --instrument required"<<std::endl; return 2; }

        // All remaining subcommands require --live and a valid instrument.
        if(!o.live){ std::cerr<<"ERROR: this subcommand requires --live"<<std::endl; return 2; }

        YdSession s(o.ydConfig, acc.username, acc.password, log, true, thr, o.live);
        if(!ready(s, t)) return 1;
        const YDInstrument* inst = s.instrument(o.instrument);
        if(!inst){ std::cerr<<"ERROR: instrument not found: "<<o.instrument<<std::endl; return 1; }
        const std::string id = inst->InstrumentID;
        const int vol = o.orderVolume >= 1 ? o.orderVolume : 1;

        if(o.test=="buy-long" || o.test=="sell-close"){
            const bool buy = o.test=="buy-long";
            const int off = buy ? YD_OF_Open : closeOffset(inst);
            // For buy-long, --duplicate N places N separate orders (offset by 1 tick)
            // to drive the sliding-window threshold alert. sell-close keeps single order.
            const int n = (o.test=="buy-long") ? std::max(1, o.duplicate) : 1;
            double base=0;
            if(!fillPrice(s, inst, at, buy, base)){ std::cerr<<"ERROR: no market price for fill"<<std::endl; return 1; }
            int ok=0;
            for(int i=0;i<n;++i){
                // Offset DOWN by 1 tick per extra order so consecutive orders stay
                // inside the limit range (buy fills above ask; sell fills below bid).
                double px = base - i*inst->Tick;
                int ref = s.sendLimitOrder(inst, buy?YD_D_Buy:YD_D_Sell, off, px, vol);
                if(ref<0){ std::cerr<<"ERROR: insertOrder rejected at #"<<(i+1)<<std::endl; continue; }
                YDOrder od{};
                if(!s.waitOrder(ref, at, terminal, od)){ std::cerr<<"ERROR: order callback timeout ref="<<ref<<std::endl; continue; }
                std::cout << id << " " << (buy?"BUY":"SELL") << " " << offName(off) << " price=" << num(px)
                          << " vol=" << vol << " ref=" << ref << " status=" << stName(od.OrderStatus)
                          << " errorNo=" << od.ErrorNo << " traded=" << od.TradeVolume << "/" << od.OrderVolume << std::endl;
                if(od.ErrorNo==0) ++ok;
            }
            return ok==n ? 0 : 1;
        }

        if(o.test=="buy-long-sell-close"){
            double bp=0;
            if(!fillPrice(s, inst, at, true, bp)){ std::cerr<<"ERROR: no ask price"<<std::endl; return 1; }
            int bRef = s.sendLimitOrder(inst, YD_D_Buy, YD_OF_Open, bp, vol);
            if(bRef<0){ std::cerr<<"ERROR: buy open rejected"<<std::endl; return 1; }
            YDOrder bo{};
            if(!s.waitOrder(bRef, at, terminal, bo)){ std::cerr<<"ERROR: buy timeout"<<std::endl; return 1; }
            std::cout << "BUY OPEN price=" << num(bp) << " status=" << stName(bo.OrderStatus)
                      << " errorNo=" << bo.ErrorNo << " traded=" << bo.TradeVolume << "/" << bo.OrderVolume << std::endl;
            if(bo.ErrorNo!=0 || bo.OrderStatus!=YD_OS_AllTraded) return 1;

            double sp=0;
            if(!fillPrice(s, inst, at, false, sp)){ std::cerr<<"ERROR: no bid price"<<std::endl; return 1; }
            const int off = closeOffset(inst);
            int sRef = s.sendLimitOrder(inst, YD_D_Sell, off, sp, bo.TradeVolume);
            if(sRef<0){ std::cerr<<"ERROR: sell close rejected"<<std::endl; return 1; }
            YDOrder so{};
            if(!s.waitOrder(sRef, at, terminal, so)){ std::cerr<<"ERROR: sell timeout"<<std::endl; return 1; }
            std::cout << "SELL CLOSE price=" << num(sp) << " status=" << stName(so.OrderStatus)
                      << " errorNo=" << so.ErrorNo << " traded=" << so.TradeVolume << "/" << so.OrderVolume << std::endl;
            return (so.ErrorNo==0 && so.OrderStatus==YD_OS_AllTraded) ? 0 : 1;
        }

        if(o.test=="buy-long-cancel"){
            const int n = std::max(1, o.duplicate);
            YDMarketData md{};
            if(!getMarket(s, inst, at, md) || !usablePrice(md.BidPrice)){ std::cerr<<"ERROR: no bid price"<<std::endl; return 1; }
            double px = md.BidPrice - inst->Tick;  // passive: below bid, will queue
            if(!usablePrice(px)) px = md.BidPrice;
            std::vector<int> refs;
            for(int i=0;i<n;++i){
                int ref = s.sendLimitOrder(inst, YD_D_Buy, YD_OF_Open, px, 1);
                if(ref<0){ std::cerr<<"ERROR: passive order rejected at #"<<(i+1)<<std::endl; break; }
                refs.push_back(ref);
                px -= inst->Tick;  // offset by 1 tick to avoid duplicate-instruction block
                if(!usablePrice(px)) px = md.BidPrice - inst->Tick;
            }
            int canceled=0;
            for(int ref : refs){
                YDOrder w{};
                if(!s.waitOrder(ref, at, [](const YDOrder& o){ return terminal(o) || o.OrderStatus==YD_OS_Queuing; }, w)) continue;
                if(terminal(w)){ if(w.OrderStatus==YD_OS_Canceled) ++canceled; continue; }
                if(s.cancelOrder(inst, w)){
                    YDOrder f{};
                    if(s.waitCancelTerminal(ref, at, f)==0 && f.OrderStatus==YD_OS_Canceled) ++canceled;
                }
            }
            std::cout << "buy-long-cancel placed=" << refs.size() << " canceled=" << canceled << std::endl;
            return canceled==(int)refs.size() ? 0 : 1;
        }

        if(o.test=="manual-order"){
            std::string d = o.direction; for(auto& c:d) c = (char)std::tolower((unsigned char)c);
            std::string of = o.offset; for(auto& c:of) c = (char)std::tolower((unsigned char)c);
            const int dir = (d=="sell"||d=="s") ? YD_D_Sell : YD_D_Buy;
            int off = YD_OF_Open;
            if(of=="close"||of=="c") off = closeOffset(inst);
            else if(of=="closetoday"||of=="today"||of=="closetd") off = YD_OF_CloseToday;
            double px = o.strictPrice ? o.price : (o.price > 0 ? o.price : 0);
            if(!usablePrice(px)){ std::cerr<<"ERROR: --price required for manual-order"<<std::endl; return 2; }
            int ref = s.sendLimitOrder(inst, dir, off, px, vol);
            if(ref<0){ std::cerr<<"ERROR: manual order rejected (likely field validation)"<<std::endl; return 1; }
            YDOrder od{};
            if(!s.waitOrder(ref, at, terminal, od)){ std::cerr<<"ERROR: manual order callback timeout"<<std::endl; return 1; }
            std::cout << id << " " << dirName(dir) << " " << offName(off) << " price=" << num(px)
                      << " vol=" << vol << " ref=" << ref << " status=" << stName(od.OrderStatus)
                      << " errorNo=" << od.ErrorNo << " traded=" << od.TradeVolume << "/" << od.OrderVolume << std::endl;
            return od.ErrorNo!=0 ? 1 : 0;
        }

        if(o.test=="fund-position"){
            auto* api = s.extendedApi();
            const YDAccount* a = api ? api->getMyAccount() : nullptr;
            const YDExtendedAccount* e0 = api ? api->getExtendedAccount(a) : nullptr;
            // getExtendedAccount returns a live pointer; snapshot values before the fill.
            const double avail0 = e0 ? e0->Available : 0.0;
            const double bal0   = e0 ? e0->Balance   : 0.0;
            const double mar0   = e0 ? e0->Margin    : 0.0;
            std::cout << "BEFORE available=" << (e0?num(e0->Available):"N/A") << " balance=" << (e0?num(e0->Balance):"N/A")
                      << " margin=" << (e0?num(e0->Margin):"N/A") << std::endl;
            double bp=0;
            if(!fillPrice(s, inst, at, true, bp)){ std::cerr<<"ERROR: no ask price"<<std::endl; return 1; }
            int ref = s.sendLimitOrder(inst, YD_D_Buy, YD_OF_Open, bp, vol);
            if(ref<0){ std::cerr<<"ERROR: buy open rejected"<<std::endl; return 1; }
            YDOrder od{};
            if(!s.waitOrder(ref, at, terminal, od)){ std::cerr<<"ERROR: buy timeout"<<std::endl; return 1; }
            const YDExtendedAccount* e1 = api ? api->getExtendedAccount(a) : nullptr;
            std::cout << "AFTER  available=" << (e1?num(e1->Available):"N/A") << " balance=" << (e1?num(e1->Balance):"N/A")
                      << " margin=" << (e1?num(e1->Margin):"N/A") << std::endl;
            if(e1){
                std::cout << "FUND_POSITION_DELTA available_delta=" << num(e1->Available - avail0)
                          << " balance_delta=" << num(e1->Balance - bal0)
                          << " margin_delta=" << num(e1->Margin - mar0) << std::endl;
            }
            std::cout << "buy filled=" << od.TradeVolume << "/" << od.OrderVolume << " status=" << stName(od.OrderStatus) << std::endl;
            return (od.ErrorNo==0 && od.OrderStatus==YD_OS_AllTraded) ? 0 : 1;
        }

        std::cerr << "ERROR: unknown --test " << o.test << std::endl;
        printUsage();
        return 2;
    }catch(const std::exception& e){
        std::cerr << "ERROR: " << e.what() << std::endl;
        return 2;
    }
}
