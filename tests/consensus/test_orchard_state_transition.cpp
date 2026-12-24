#include "orchard_state_test_fixture.h"
int main(int argc,char**argv) {
    try {
        Require(argc==2); const std::string base=argv[1];
        const auto shield=AuthorizedPreFork(base,false,110);
        const auto spend=AuthorizedPreFork(base,true,111);
        const std::vector<VerifiedOrchardAuthorizations> shields{shield}, spends{spend};
        OrchardBlockContext c{111,H(2),H(1),111,Fixture(base).domain};
        unsigned anchor_reads=0,nf_reads=0;
        OrchardStateLookups view{
            [&](const uint256&)->StatusOr<bool>{++anchor_reads;return false;},
            [&](const uint256&)->StatusOr<bool>{++nf_reads;return false;}};
        const auto funded=PrepareOrchardStateTransition(c,std::nullopt,shields,view);
        Require(!funded.Parent() && funded.Next().pool_balance==5000 && funded.Next().tree_size==2);
        Require(funded.Nullifiers().size()==2 && funded.Flows().size()==1 && funded.Fees()==666);
        Require(anchor_reads==0 && nf_reads==2);
        const auto expected_anchor=Load(base+"/prefork-spend.anchor");
        Require(std::equal(expected_anchor.begin(),expected_anchor.end(),funded.Next().anchor.begin()));
        auto next=c;next.height++;next.parent_hash=c.block_hash;next.block_hash=H(3);
        view.active_anchor=[&](const uint256& a)->StatusOr<bool>{return a==funded.Next().anchor;};
        const auto paid=PrepareOrchardStateTransition(next,funded.Next(),spends,view);
        Require(paid.Next().pool_balance==4500 && paid.Next().tree_size==4 && paid.Fees()==666);
        Require(paid.Parent()==funded.Next());
        const auto untouched=PrepareOrchardStateTransition(next,funded.Next(),{},view);
        Require(untouched.Next().pool_balance==5000 && untouched.Next().frontier==funded.Next().frontier);
        Require(untouched.Next().anchor==funded.Next().anchor && untouched.Fees()==0);
        auto disabled=c;disabled.activation_height=UINT32_MAX;
        StateReject(StateError::Inactive,[&]{(void)PrepareOrchardStateTransition(disabled,{},shields,view);});
        StateReject(StateError::ParentState,[&]{(void)PrepareOrchardStateTransition(next,{},spends,view);});
        StateReject(StateError::ParentState,[&]{(void)PrepareOrchardStateTransition(c,funded.Next(),shields,view);});
        for (int kind=0;kind<5;++kind) {
            auto bad=funded.Next();
            if(kind==0) bad.anchor=H(99); if(kind==1) bad.tree_size++;
            if(kind==2) bad.frontier.push_back(0); if(kind==3) bad.block_hash=H(99);
            if(kind==4) bad.height--;
            try {
                (void)PrepareOrchardStateTransition(next,bad,spends,view);
                throw std::runtime_error("invalid parent accepted, case " + std::to_string(kind));
            } catch(const OrchardStateError& e) {
                if(e.Code()!=StateError::ParentState)
                    throw std::runtime_error("wrong parent error, case " + std::to_string(kind));
            }
        }
#ifdef DINERO_SHIELDED_REGTEST_FORK
        // The native tree reports the backend's own status, so a fault of this
        // node stays apart from a malformed value.
        orchard::Hash no_leaf;no_leaf.fill(0xff);
        std::int32_t status=0;
        try {(void)orchard::OrchardFrontier::Empty().AppendNative({&no_leaf,1},0);}
        catch(const orchard::BackendError& e) {status=e.Status();}
        Require(status==DINERO_ORCHARD_ENCODING);
#endif
        auto poor=funded.Next();poor.pool_balance=499;
        StateReject(StateError::PoolBalance,[&]{(void)PrepareOrchardStateTransition(next,poor,spends,view);});
        const std::vector<VerifiedOrchardAuthorizations> repeated{shield,shield};
        StateReject(StateError::DuplicateTransaction,[&]{(void)PrepareOrchardStateTransition(c,{},repeated,view);});
        StateReject(StateError::Context,[&]{(void)PrepareOrchardStateTransition(next,funded.Next(),shields,view);});
        auto wrong_domain=c;wrong_domain.domain.network_code=1;
        StateReject(StateError::Context,[&]{(void)PrepareOrchardStateTransition(wrong_domain,{},shields,view);});
        view.active_anchor=[](const uint256&)->StatusOr<bool>{return false;};
        StateReject(StateError::Anchor,[&]{(void)PrepareOrchardStateTransition(next,funded.Next(),spends,view);});
        view.active_anchor=[](const uint256&)->StatusOr<bool>{return Status::Io;};
        LookupReject(Status::Io,[&]{(void)PrepareOrchardStateTransition(next,funded.Next(),spends,view);});
        view.spent_nullifier=[](const uint256&)->StatusOr<bool>{return true;};
        StateReject(StateError::SpentNullifier,[&]{(void)PrepareOrchardStateTransition(c,{},shields,view);});
        view.spent_nullifier=[](const uint256&)->StatusOr<bool>{return Status::Corruption;};
        LookupReject(Status::Corruption,[&]{(void)PrepareOrchardStateTransition(c,{},shields,view);});
        view.spent_nullifier={};
        LookupReject(Status::Internal,[&]{(void)PrepareOrchardStateTransition(c,{},shields,view);});
        Require(funded.Next().pool_balance==5000 && funded.Next().tree_size==2);

        // Every bundle's anchor, whatever its flags, from the anchor rule height.
        Require(OrchardAnchorRuleHeight(0)==180000 && OrchardAnchorRuleHeight(1)==UINT32_MAX);
        Require(OrchardAnchorRuleHeight(2)==0 && Fixture(base).domain.network_code==2);
        StateReject(StateError::Context,[&]{(void)OrchardAnchorRuleHeight(3);});
        const std::vector<VerifiedOrchardAuthorizations> anchored_at_activation{
            AuthorizedPreFork(base,false,110,"/prefork-anchored-shield.bundle")};
        const std::vector<VerifiedOrchardAuthorizations> anchored{
            AuthorizedPreFork(base,false,111,"/prefork-anchored-shield.bundle")};
        OrchardStateLookups strict{
            [&](const uint256& a)->StatusOr<bool>{return a==funded.Next().anchor;},
            [](const uint256&)->StatusOr<bool>{return false;}};
        // Spends disabled, anchor = a real root of the funded parent: accepted.
        const auto anchored_ok=PrepareOrchardStateTransition(next,funded.Next(),anchored,strict);
        Require(anchored_ok.Next().pool_balance==10000 && anchored_ok.Next().tree_size==4);
        CheckOrchardAnchorPolicy(anchored,strict);
        // The same root unknown to the selected parent: refused by consensus and policy.
        OrchardStateLookups unknown{
            [](const uint256&)->StatusOr<bool>{return false;},
            [](const uint256&)->StatusOr<bool>{return false;}};
        // At activation no root exists yet: refused as an anchor, not a lookup error.
        StateReject(StateError::Anchor,[&]{(void)PrepareOrchardStateTransition(c,{},anchored_at_activation,unknown);});
        StateReject(StateError::Anchor,[&]{(void)PrepareOrchardStateTransition(next,funded.Next(),anchored,unknown);});
        StateReject(StateError::Anchor,[&]{CheckOrchardAnchorPolicy(anchored,unknown);});
        unknown.active_anchor=[](const uint256&)->StatusOr<bool>{return Status::Io;};
        LookupReject(Status::Io,[&]{CheckOrchardAnchorPolicy(anchored,unknown);});
        // An empty-root shield (every shield this wallet builds) needs no lookup.
        unknown.active_anchor={};
        CheckOrchardAnchorPolicy(shields,unknown);
        (void)PrepareOrchardStateTransition(c,{},shields,unknown);
        // Below the anchor rule height (mainnet before 180000) consensus
        // is exactly as before: a spends-disabled bundle's anchor is not
        // checked, a spending bundle's is. Relay policy refuses the former.
        auto mainnet=c;mainnet.height=20001;mainnet.activation_height=20001;mainnet.domain.network_code=0;
        auto mainnet_next=next;mainnet_next.height=20002;mainnet_next.activation_height=20001;mainnet_next.domain.network_code=0;
        Require(mainnet.height<OrchardAnchorRuleHeight(0));
        const std::vector<VerifiedOrchardAuthorizations> mainnet_anchored_at_activation{
            Authorized(base,false,20000,"/mainnet-anchored-shield.bundle",0)};
        const std::vector<VerifiedOrchardAuthorizations> mainnet_anchored{
            Authorized(base,false,20001,"/mainnet-anchored-shield.bundle",0)};
        const std::vector<VerifiedOrchardAuthorizations> mainnet_spends{
            Authorized(base,true,20001,"/mainnet-spend.bundle",0)};
        unknown.active_anchor=[](const uint256&)->StatusOr<bool>{return false;};
        const auto off_activation=PrepareOrchardStateTransition(mainnet,{},mainnet_anchored_at_activation,unknown);
        Require(off_activation.Next().pool_balance==5000 && off_activation.Next().tree_size==2);
        const auto off=PrepareOrchardStateTransition(mainnet_next,off_activation.Next(),mainnet_anchored,unknown);
        Require(off.Next().pool_balance==10000 && off.Next().tree_size==4);
        StateReject(StateError::Anchor,[&]{CheckOrchardAnchorPolicy(mainnet_anchored,unknown);});
        StateReject(StateError::Anchor,[&]{(void)PrepareOrchardStateTransition(mainnet_next,off_activation.Next(),mainnet_spends,unknown);});
        // This is a lookup-policy unit case: the supplied selected-anchor
        // lookup knows the original signed spend's synthetic anchor.
        const auto mainnet_spend_anchor=Load(base+"/combined-spend.anchor");
        strict.active_anchor=[&](const uint256& a)->StatusOr<bool>{
            return std::equal(mainnet_spend_anchor.begin(),mainnet_spend_anchor.end(),a.begin());
        };
        const auto off_paid=PrepareOrchardStateTransition(mainnet_next,off_activation.Next(),mainnet_spends,strict);
        Require(off_paid.Next().pool_balance==4500);
        // Mainnet boundary: the block before the rule height is unchanged, the
        // rule height itself checks every bundle's anchor. Authorized(...,h)
        // builds a transaction for block h+1.
        const uint32_t rule=OrchardAnchorRuleHeight(0);
        auto below=mainnet;below.height=rule-1;below.activation_height=rule-1;
        auto at=mainnet;at.height=rule;at.activation_height=rule;
        const std::vector<VerifiedOrchardAuthorizations> anchored_below{
            Authorized(base,false,rule-2,"/mainnet-anchored-shield.bundle",0)};
        const std::vector<VerifiedOrchardAuthorizations> anchored_at{
            Authorized(base,false,rule-1,"/mainnet-anchored-shield.bundle",0)};
        const auto below_ok=PrepareOrchardStateTransition(below,{},anchored_below,unknown);
        Require(below_ok.Next().pool_balance==5000 && below_ok.Next().tree_size==2);
        StateReject(StateError::Anchor,[&]{(void)PrepareOrchardStateTransition(at,{},anchored_at,unknown);});
        std::cout<<"Orchard state transition: honest funding/spend, parent/tree binding, anchors (every bundle from the anchor rule height, unchanged below it, and relay policy), nullifiers, activation, pool and lookup failure separation passed\n";
    } catch(const std::exception&e){std::cerr<<e.what()<<'\n';return 1;}
}
