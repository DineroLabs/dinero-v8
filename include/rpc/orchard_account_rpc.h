#pragma once
#include "rpc/rpc_registry.h"
#include <string>
bool rpc_context_native_v3_ordinary_inventory_ready(const ExecutionContext&,const std::string& wallet_name);
din::Json rpc_context_wallet_orchard_getnewaddress(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_createaccount(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_exportviewingkey(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_enrollpreactivation(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_recoveraccount0(const ExecutionContext&,const din::Json&);
void RegisterOrchardAccountRpc();
din::Json rpc_context_wallet_orchard_listoperations(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_listaccounts(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_queuespend(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_finishspend(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_queueshield(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_finishshield(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_cancelreserved(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_estimatefee(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_cancelsigned(const ExecutionContext&,const din::Json&);
din::Json rpc_context_wallet_orchard_getbalance(const ExecutionContext&,const din::Json&);
// Read-only, wallet-scoped mobile recovery observation. Never authorizes a spend.
din::Json rpc_context_wallet_orchard_getreadiness(const ExecutionContext&,const din::Json&);

// Registry bootstrap: explicit intended name, no wallet switching or enrollment.
din::Json rpc_context_wallet_orchard_getwalletbinding(const ExecutionContext&,const din::Json&);

// Read-only chain rule observation; does not select or authorize a wallet.
din::Json rpc_context_orchard_getactivationstatus(const ExecutionContext&,const din::Json&);

// Explicitly paginated selected-checkpoint receipts, including spent notes/change.
din::Json rpc_context_wallet_orchard_listreceived(const ExecutionContext&,const din::Json&);
