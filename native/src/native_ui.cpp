#include "xenon/native_ui.hpp"
#include "xenon/broker.hpp"
#include "xenon/agent_activity.hpp"
#include "xenon/agent_setup.hpp"
#include "xenon/local_security.hpp"
#include "xenon/cef_engine.hpp"
#include "xenon/vault.hpp"
#include "xenon/extension_store.hpp"
#include "xenon/web_store.hpp"
#include "xenon/file_policy.hpp"
#include "xenon/dialog_notices.hpp"
#include "xenon/branding.hpp"
#include "xenon/updater.hpp"
#include "xenon/version.hpp"
#include "xenon/ui_theme.hpp"
#include <commctrl.h>
#include <windows.h>
#include <commdlg.h>
#include <windowsx.h>
#include <wtsapi32.h>
#include <shobjidl.h>
#include <shellapi.h>
#include <wincrypt.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace xenon {
namespace {
std::wstring wide(const std::string& s){if(s.empty())return {};int n=MultiByteToWideChar(CP_UTF8,0,s.data(),static_cast<int>(s.size()),nullptr,0);std::wstring v(n,L'\0');MultiByteToWideChar(CP_UTF8,0,s.data(),static_cast<int>(s.size()),v.data(),n);return v;}
std::string utf8(const std::wstring& s){if(s.empty())return {};int n=WideCharToMultiByte(CP_UTF8,0,s.data(),static_cast<int>(s.size()),nullptr,0,nullptr,nullptr);std::string v(n,'\0');WideCharToMultiByte(CP_UTF8,0,s.data(),static_cast<int>(s.size()),v.data(),n,nullptr,nullptr);return v;}
std::string str(const Json& j,const char* key){auto i=j.find(key);return i!=j.end()&&i->is_string()?i->get<std::string>():"";}
std::string compact(const std::string& text,size_t limit){if(text.size()<=limit)return text;while(limit&&(static_cast<unsigned char>(text[limit])&0xc0)==0x80)--limit;return text.substr(0,limit)+"…";}
enum Id { Pairings=101,Approve,Deny,Clients,Workspaces,Share,Tabs,Take,Workers,Give,Stop,ResumeAuth,
          Origin,Username,Password,Label,Save,Import,Accounts,DeleteAccount,Grant,NewWorkspace,UploadGrant,Status,Revoke,PrivateWorkspace,RestoreSession,DialogAccept,DialogDismiss,DialogText,RemoveWorkspace,FillSavedAccount,CheckUpdates,PageClients,PageWorkspaces,PagePasswords,ConfigureClient,ConfigureWorkspace,ClientFiles,ClientAccountGrant,AccountRevoke,DialogMessage,SectionTitle,Brand,
          PageExtensions,ExtensionList,ExtensionLoad,ExtensionToggle,ExtensionRemove,ExtensionOptions,ExtensionPopup,CloseWorkspaceTabs,
          PageDeveloper,DeveloperToggle,DeveloperClear,DeveloperCommands,DeveloperDetails,DeveloperImage,
          UncertainClickToggle,UncertainClickFolder,UncertainClickClear,UncertainClickStatus,
          AccountGroupToggle,SaveSensitive,ExtensionWebStore,
          PageActivity=200,ActivitySummary,ActivityTabs,ActivityVisit,ActivityManage,ActivityRecent,
          PageSetup=210,SetupFormat,SetupAccess,SetupState,SetupCommand,SetupCopy,SetupApprove,SetupDeny,SetupRestart,SetupOpen };
constexpr UINT LoginNotice=WM_APP+41;
constexpr UINT DialogNotice=WM_APP+42;
constexpr UINT RemovalNotice=WM_APP+43;
constexpr UINT AutofillNotice=WM_APP+44;
constexpr UINT StatusNotice=WM_APP+45;
// Section buttons; Extensions was added after the original three.
int page_button(int page){return page==6?PageSetup:page==5?PageActivity:page==4?PageDeveloper:page==3?PageExtensions:PageClients+page;}
int button_page(int id){return id==PageSetup?6:id==PageActivity?5:id==PageDeveloper?4:id==PageExtensions?3:id>=PageClients&&id<=PagePasswords?id-PageClients:-1;}
enum class TextTone : INT_PTR { normal=0, muted=1, heading=2, brand=3, brand_muted=4, status=5 };
enum class ButtonTone : INT_PTR { normal=0, primary=1, caution=2 };
constexpr wchar_t TextToneProperty[]=L"Xenon.TextTone";
constexpr wchar_t ButtonToneProperty[]=L"Xenon.ButtonTone";
constexpr COLORREF Canvas=RGB(238,245,246),Surface=RGB(255,255,255),Ink=RGB(23,49,61),Muted=RGB(81,108,119);
constexpr COLORREF Navy=RGB(9,37,50),Teal=RGB(5,119,125),Border=RGB(206,222,226),PaleTeal=RGB(184,232,230);
bool high_contrast(){HIGHCONTRASTW value{sizeof(value)};return SystemParametersInfoW(SPI_GETHIGHCONTRAST,sizeof(value),&value,0)&&(value.dwFlags&HCF_HIGHCONTRASTON);}
}
struct NativeUi::Impl {
  Broker& broker;CefEngine& engine;Vault& vault;FilePolicy& files;ExtensionStore& extensions;
  // Replies that may arrive on a broker or engine thread post status here.
  struct StatusQueue {std::mutex mutex;std::deque<std::wstring> values;};
  std::shared_ptr<StatusQueue> status_queue=std::make_shared<StatusQueue>();
  std::vector<Json> extension_rows;
  struct ExtensionDownload {
    std::mutex mutex;std::atomic_bool cancel=false;bool done=false;
    std::optional<web_store::Package> package;std::string error;
  };
  std::shared_ptr<ExtensionDownload> extension_download;
  std::thread extension_worker;
  HWND extension_window{},extension_link{},extension_review{},extension_action{},extension_confirm{},extension_message{};
  std::optional<web_store::Package> extension_package;
  HWND window{};HFONT font{},heading_font{},brand_font{},small_font{};
  HBRUSH canvas_brush=CreateSolidBrush(Canvas),surface_brush=CreateSolidBrush(Surface),navy_brush=CreateSolidBrush(Navy);
  std::map<int,HWND> controls;std::map<int,std::vector<Json>> rows;
  Json developer_selected;std::unique_ptr<Gdiplus::Bitmap> developer_bitmap;IStream* developer_stream{};
  void clear_developer_image(){developer_bitmap.reset();if(developer_stream){developer_stream->Release();developer_stream=nullptr;}}
  void refresh_developer(){
    const auto trace=broker.developer_trace();
    SetWindowTextW(controls.at(DeveloperToggle),trace.value("enabled",false)?ui::tr(L"Disable developer mode"):ui::tr(L"Enable developer mode"));
    const auto collection=engine.uncertain_click_log_status();
    SetWindowTextW(controls.at(UncertainClickToggle),collection.value("enabled",false)?ui::tr(L"Stop collecting uncertain clicks"):ui::tr(L"Collect uncertain agent clicks"));
    const auto summary=std::wstring(collection.value("enabled",false)?ui::tr(L"Collecting locally"):ui::tr(L"Collection off"))+L" · "+std::to_wstring(collection.value("recordsThisSession",size_t{}));
    SetWindowTextW(controls.at(UncertainClickStatus),summary.c_str());
    Json entries=Json::array();for(auto it=trace["entries"].rbegin();it!=trace["entries"].rend();++it)entries.push_back(*it);
    list(DeveloperCommands,entries,"traceId",[](const Json& row){const auto params=row["request"].is_object()?row["request"].value("params",Json::object()):Json::object();
      return "#"+str(row,"traceId")+" · "+str(row,"method")+" · "+str(row,"status")+" · "+str(params,"agentSessionId")+" · "+str(params,"tabId");});
    auto row=selected(DeveloperCommands);if(row==developer_selected)return;developer_selected=row;clear_developer_image();
    const auto encoded=str(row,"screenshot");
    if(!encoded.empty()){
      DWORD size{};if(CryptStringToBinaryA(encoded.data(),static_cast<DWORD>(encoded.size()),CRYPT_STRING_BASE64,nullptr,&size,nullptr,nullptr)){
        std::vector<BYTE> bytes(size);if(CryptStringToBinaryA(encoded.data(),static_cast<DWORD>(encoded.size()),CRYPT_STRING_BASE64,bytes.data(),&size,nullptr,nullptr)&&SUCCEEDED(CreateStreamOnHGlobal(nullptr,TRUE,&developer_stream))){
          ULONG written{};LARGE_INTEGER start{};
          if(SUCCEEDED(developer_stream->Write(bytes.data(),size,&written))&&written==size&&SUCCEEDED(developer_stream->Seek(start,STREAM_SEEK_SET,nullptr))){
            developer_bitmap.reset(Gdiplus::Bitmap::FromStream(developer_stream));
            if(!developer_bitmap||developer_bitmap->GetLastStatus()!=Gdiplus::Ok)clear_developer_image();
          }else clear_developer_image();
        }
      }
    }
    row.erase("screenshot");auto details=row.empty()?std::wstring(ui::tr(L"Enable developer mode, then select a command. Observations show the evidence returned to the agent.")):wide(row.dump(2));
    for(size_t pos=0;(pos=details.find(L'\n',pos))!=std::wstring::npos;pos+=2)details.insert(pos,L"\r");
    SetWindowTextW(controls.at(DeveloperDetails),details.c_str());InvalidateRect(controls.at(DeveloperImage),nullptr,TRUE);
  }
  void draw_developer_image(const DRAWITEMSTRUCT& item){
    const auto colors=ui::palette();auto brush=CreateSolidBrush(colors.surface);FillRect(item.hDC,&item.rcItem,brush);DeleteObject(brush);
    if(developer_bitmap){const auto w=developer_bitmap->GetWidth(),h=developer_bitmap->GetHeight();if(!w||!h)return;
      const double scale=std::min(double(item.rcItem.right-item.rcItem.left)/w,double(item.rcItem.bottom-item.rcItem.top)/h);
      const int width=static_cast<int>(w*scale),height=static_cast<int>(h*scale);Gdiplus::Graphics graphics(item.hDC);
      graphics.DrawImage(developer_bitmap.get(),item.rcItem.left+(item.rcItem.right-item.rcItem.left-width)/2,item.rcItem.top+(item.rcItem.bottom-item.rcItem.top-height)/2,width,height);
    }else{SetBkMode(item.hDC,TRANSPARENT);SetTextColor(item.hDC,colors.muted);auto bounds=item.rcItem;DrawTextW(item.hDC,ui::tr(L"No screenshot in this response"),-1,&bounds,DT_CENTER|DT_VCENTER|DT_SINGLELINE);}
  }
  struct PromptLayout {SIZE original{};HFONT face{};std::vector<std::pair<HWND,RECT>> children;};
  std::map<HWND,PromptLayout> prompt_layouts;
  void remember_prompt(HWND target){PromptLayout layout;RECT parent{};GetClientRect(target,&parent);layout.original={parent.right,parent.bottom};layout.face=ui::font(target);
    for(auto child=GetWindow(target,GW_CHILD);child;child=GetWindow(child,GW_HWNDNEXT)){RECT rect{};GetWindowRect(child,&rect);MapWindowPoints(nullptr,target,reinterpret_cast<POINT*>(&rect),2);layout.children.emplace_back(child,rect);SendMessageW(child,WM_SETFONT,reinterpret_cast<WPARAM>(layout.face),TRUE);ui::control_theme(child);}prompt_layouts[target]=std::move(layout);}
  void resize_prompt(HWND target){auto found=prompt_layouts.find(target);if(found==prompt_layouts.end())return;RECT parent{};GetClientRect(target,&parent);const auto& layout=found->second;
    for(const auto& [child,r]:layout.children)MoveWindow(child,MulDiv(r.left,parent.right,layout.original.cx),MulDiv(r.top,parent.bottom,layout.original.cy),MulDiv(r.right-r.left,parent.right,layout.original.cx),MulDiv(r.bottom-r.top,parent.bottom,layout.original.cy),TRUE);}
  HWND file_window{},file_list{};std::string file_scope;std::vector<Json> file_rows;
  struct LoginNoticeEntry {std::string id;HWND owner{};};
  std::deque<LoginNoticeEntry> login_notices;
  HWND login_window{},login_accept{},login_status{},login_sensitive{};
  std::string login_candidate;
  struct AutofillNoticeEntry {Json offer;HWND owner{};bool manual{};};
  std::deque<AutofillNoticeEntry> autofill_notices;
  std::set<std::string> manual_autofill_tabs,toolbar_autofill_tabs;
  HWND autofill_window{};
  Json autofill_offer=Json::object();bool autofill_pending=false;
  int autofill_hot=-1,autofill_pressed=-1,autofill_keyboard=-1;ULONGLONG autofill_shown{};std::vector<std::wstring> autofill_agents;
  struct AutofillResult {std::string offer_id,tab_id;bool request{};Json value;};
  struct AutofillResults {std::mutex mutex;bool alive=true;std::deque<AutofillResult> values;};
  std::shared_ptr<AutofillResults> autofill_results=std::make_shared<AutofillResults>();
  DialogNotices dialog_notices;
  struct RemovalResults {std::mutex mutex;std::deque<Json> values;};
  std::shared_ptr<RemovalResults> removal_results=std::make_shared<RemovalResults>();
  enum class UpdatePhase { idle,checking,current,available,downloading,ready,launching,launched,canceled,failed };
  struct UpdateState {
    std::mutex mutex;std::atomic_bool cancel=false;bool alive=true;
    UpdatePhase phase=UpdatePhase::idle;std::optional<updates::Release> release;
    std::filesystem::path installer;std::string message=ui::tr8("Check for a newer Xenon release when you are ready.");
    std::shared_ptr<updates::InstallerLaunch> prepared;
    uint64_t downloaded{},total{},revision{};
  };
  std::shared_ptr<UpdateState> update_state=std::make_shared<UpdateState>();
  std::function<void(std::shared_ptr<updates::InstallerLaunch>)> update_install_callback;
  int page{},building_page{-1};
  std::optional<ui::Palette> applied_palette;
  struct Placement {HWND control{};RECT bounds{};int page{-1};};
  std::vector<Placement> placements;
  struct Configuration {Impl* owner{};HWND window{},resources{},clients{};HFONT face{};bool workspace{},creating{};std::string id,client;Json client_rows=Json::array(),resource_rows=Json::array();};
  std::vector<std::unique_ptr<Configuration>> configurations;
  static HWND config_control(Configuration& config,int id){return GetDlgItem(config.window,id);}
  static bool checked(Configuration& config,int id){return SendMessageW(config_control(config,id),BM_GETCHECK,0,0)==BST_CHECKED;}
  static void check(Configuration& config,int id,bool value){SendMessageW(config_control(config,id),BM_SETCHECK,value?BST_CHECKED:BST_UNCHECKED,0);}
  void config_resources(Configuration& config){
    config.resource_rows=Json::array();ListView_DeleteAllItems(config.resources);
    const auto scope=config.workspace?config.id:client_file_scope(config.client);
    std::vector<std::string> scopes{scope};if(config.workspace&&!config.client.empty())scopes.push_back(client_file_scope(config.client));
    std::set<std::string> added;
    for(const auto& resource_scope:scopes)for(const auto& [command,key,id]:std::vector<std::tuple<bool,const char*,const char*>>{{true,"folders","folderId"},{false,"files","fileId"}}){
      auto result=command?files.list_folders(resource_scope):files.list_files(resource_scope);
      if(result.value("ok",false))for(auto item:result["result"][key])if(added.insert(str(item,id)).second){item["resourceId"]=str(item,id);item["kind"]=command?"Folder":"File";item["scope"]=resource_scope;config.resource_rows.push_back(std::move(item));}
    }
    const auto state=broker.state();const auto accounts=vault.list_accounts();
    WorkspaceAccess access;for(const auto& workspace:state["workspaces"])if(str(workspace,"workspaceId")==config.id)if(workspace["access"].contains(config.client))access=WorkspaceAccess::read(workspace["access"][config.client]);
    bool client_defaults=false;for(const auto& client:state["clients"])if(str(client,"clientId")==config.client)client_defaults=client.value("policy",Json::object()).value("defaultAccounts",false);
    if(accounts.value("ok",false))for(auto account:accounts["result"]["accounts"]){bool granted=false;const bool default_group=str(account,"group")=="default";
      for(const auto& grant:state["accountGrants"])if(str(grant,"clientId")==config.client&&str(grant,"accountId")==str(account,"accountId")&&(!config.workspace||str(grant,"workspaceId").empty()||str(grant,"workspaceId")==config.id))granted=true;
      // A workspace lists the accounts this client can reach there, so Default
      // accounts covered by a group grant can still form a restriction.
      if(config.workspace&&!granted&&!(default_group&&(client_defaults||access.default_accounts)))continue;
      account["resourceId"]=str(account,"accountId");account["name"]=str(account,"label")+" · "+str(account,"origin");account["kind"]="Account";account["kindLabel"]=default_group?"Default account":"Sensitive account";account["granted"]=granted;config.resource_rows.push_back(std::move(account));
    }
    int index=0;for(const auto& item:config.resource_rows){auto title=wide(str(item,"name"));LVITEMW row{};row.mask=LVIF_TEXT;row.iItem=index;row.pszText=title.data();ListView_InsertItem(config.resources,&row);auto kind=wide(ui::tr8(item.contains("kindLabel")?str(item,"kindLabel").c_str():str(item,"kind").c_str()));ListView_SetItemText(config.resources,index,1,kind.data());
      const auto id=str(item,"resourceId");const bool account=str(item,"kind")=="Account";
      ListView_SetCheckState(config.resources,index,config.workspace?(account?(!access.restrict_accounts||access.account_ids.contains(id)):(!access.restrict_files||access.file_ids.contains(id))):item.value("granted",false));++index;
    }
  }
  void load_configuration(Configuration& config){
    const auto state=broker.state();Json policy=Json::object();bool allowed=false;
    for(int id=20;id<=29;++id)EnableWindow(config_control(config,id),!config.workspace||!config.client.empty());
    if(config.workspace){for(const auto& workspace:state["workspaces"])if(str(workspace,"workspaceId")==config.id){
      if(GetFocus()!=config_control(config,10))SetWindowTextW(config_control(config,10),wide(str(workspace,"displayName")).c_str());
      check(config,35,workspace.value("agentsCanCloseTabs",true));
      if(workspace["access"].contains(config.client)){policy=workspace["access"][config.client];allowed=true;}
    }}else for(const auto& client:state["clients"])if(str(client,"clientId")==config.client)policy=client["policy"];
    check(config,20,policy.value("interaction",false));check(config,21,policy.value("uploads",false));check(config,22,policy.value("downloads",false));check(config,23,policy.value("savedAccounts",false));
    check(config,24,config.workspace?allowed:policy.value("automaticWorkspaces",false));check(config,25,policy.value("inheritFiles",false));check(config,26,policy.value("inheritAccounts",false));
    check(config,27,policy.value("restrictFiles",false));check(config,28,policy.value("restrictAccounts",false));check(config,29,policy.value("defaultAccounts",false));
    SetWindowTextW(config_control(config,30),std::to_wstring(policy.value("maxWorkers",4)).c_str());SetWindowTextW(config_control(config,31),std::to_wstring(policy.value("maxAutomaticWorkspaces",4)).c_str());config_resources(config);
  }
  void save_configuration(Configuration& config){
    try{
      const auto name=ui::text(config_control(config,10));
      if(config.creating){if(!valid_workspace_name(name))throw std::runtime_error("Enter a workspace name with at most 80 characters and no control characters.");
        broker.open_human_workspace("about:blank",[this](Json value){result(value);refresh();},false,name);DestroyWindow(config.window);return;}
      Capabilities capabilities{checked(config,20),checked(config,21),checked(config,22),checked(config,23)};
      bool saved=false;
      if(config.workspace){saved=broker.rename_workspace(config.id,name);saved=broker.set_agents_close_tabs(config.id,checked(config,35))&&saved;if(!config.client.empty()){
          if(!checked(config,24))saved=broker.configure_workspace_client(config.id,config.client,std::nullopt)&&saved;
          else {WorkspaceAccess access;access.capabilities=capabilities;access.inherit_files=checked(config,25);access.inherit_accounts=checked(config,26);access.restrict_files=checked(config,27);access.restrict_accounts=checked(config,28);access.default_accounts=checked(config,29);
            for(size_t n=0;n<config.resource_rows.size();++n)if(ListView_GetCheckState(config.resources,n)){auto item=config.resource_rows[n];(str(item,"kind")=="Account"?access.account_ids:access.file_ids).insert(str(item,"resourceId"));}
            saved=broker.configure_workspace_client(config.id,config.client,access)&&saved;}
        }}else {const auto workers=ui::text(config_control(config,30)),workspaces=ui::text(config_control(config,31));
          if(workers.empty()||workspaces.empty()||!std::all_of(workers.begin(),workers.end(),::isdigit)||!std::all_of(workspaces.begin(),workspaces.end(),::isdigit))throw std::runtime_error("Enter numeric quotas.");
          ClientPolicy policy{capabilities,checked(config,24),std::stoul(workers),std::stoul(workspaces),checked(config,29)};saved=broker.configure_client(config.client,policy);
          for(size_t n=0;n<config.resource_rows.size();++n){const auto& item=config.resource_rows[n];if(str(item,"kind")!="Account")continue;const auto account=str(item,"accountId");
            if(ListView_GetCheckState(config.resources,n))saved=broker.grant_client_account(config.client,account,str(item,"origin"))&&saved;
            else saved=broker.revoke_account(config.client,"",account)&&saved;
          }
        }
      SetWindowTextW(config_control(config,40),saved?ui::tr(L"Saved. Effective permissions also depend on the client's overall policy."):ui::tr(L"Could not save all changes. Review permissions and retry."));refresh();
    }catch(const std::exception& error){SetWindowTextW(config_control(config,40),ui::error_text(error.what()).c_str());}
  }
  static LRESULT CALLBACK config_proc(HWND window,UINT message,WPARAM wp,LPARAM lp){
    try { return dispatch_configuration(window,message,wp,lp); }
    catch(...) { return message==WM_NCCREATE?FALSE:message==WM_CREATE?-1:0; }
  }
  static LRESULT dispatch_configuration(HWND window,UINT message,WPARAM wp,LPARAM lp){
    auto config=reinterpret_cast<Configuration*>(GetWindowLongPtrW(window,GWLP_USERDATA));
    if(message==WM_NCCREATE){config=static_cast<Configuration*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);config->window=window;SetWindowLongPtrW(window,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(config));}
    if(!config)return DefWindowProcW(window,message,wp,lp);auto owner=config->owner;LRESULT themed{};if(owner->theme_message(window,message,wp,lp,themed))return themed;
    if(message==WM_COMMAND){const int id=LOWORD(wp);
      if(id==1)owner->save_configuration(*config);
      else if(id==2)DestroyWindow(window);
      else if(id==11&&HIWORD(wp)==LBN_SELCHANGE){const auto index=SendMessageW(config->clients,LB_GETCURSEL,0,0);config->client=index>=0&&static_cast<size_t>(index)<config->client_rows.size()?str(config->client_rows[index],"clientId"):"";owner->load_configuration(*config);}
      else if(id==3||id==4){try{auto path=id==3?owner->pick(false):owner->pick_folder();if(!path.empty()){auto scope=config->workspace?config->id:client_file_scope(config->client);owner->result(id==3?owner->files.grant_upload(scope,path):owner->files.grant_folder(scope,path));owner->broker.resource_changed(config->workspace?"":config->client);owner->config_resources(*config);}}catch(...){SetWindowTextW(config_control(*config,40),ui::tr(L"This resource could not be granted."));}}
      else if(id==5){const auto index=ListView_GetNextItem(config->resources,-1,LVNI_SELECTED);if(index>=0&&static_cast<size_t>(index)<config->resource_rows.size()){const auto item=config->resource_rows[index];if(str(item,"kind")=="Account")owner->broker.revoke_account(config->client,config->workspace?config->id:"",str(item,"accountId"));else owner->files.revoke_grant(str(item,"scope"),str(item,"resourceId"));owner->broker.resource_changed(config->workspace?"":config->client);owner->config_resources(*config);}}
      return 0;
    }
    if(message==WM_SIZE){RECT rect{};GetClientRect(window,&rect);const int d=GetDpiForWindow(window),width=MulDiv(rect.right,96,d),height=MulDiv(rect.bottom,96,d);auto move=[&](int id,int x,int y,int w,int h){MoveWindow(config_control(*config,id),ui::dip(window,x),ui::dip(window,y),ui::dip(window,w),ui::dip(window,h),TRUE);};
      if(config->workspace&&!config->creating){const int half=(width-60)/2;move(10,20,44,half,30);move(35,40+half,46,half,26);}else move(10,20,44,width-40,30);
      if(config->creating){move(40,20,100,width-40,height-170);move(1,20,height-52,160,32);move(2,width-140,height-52,120,32);return 0;}
      move(11,20,112,220,height-190);move(12,20,86,220,22);
      const int x=config->workspace?260:20,w=width-x-20;
      if(!config->workspace){ShowWindow(config_control(*config,11),SW_HIDE);ShowWindow(config_control(*config,12),SW_HIDE);}
      for(int n=0;n<4;++n)move(20+n,x,98+n*30,w,26);
      move(24,x,226,w/2,26);move(29,x+w/2,226,w/2,26);move(25,x,260,w/2,26);move(26,x+w/2,260,w/2,26);move(27,x,292,w/2,26);move(28,x+w/2,292,w/2,26);
      move(32,x,265,145,24);move(30,x+150,261,70,28);move(33,x+240,265,180,24);move(31,x+425,261,70,28);
      move(34,x,328,w,25);move(13,x,357,w,std::max(80,height-505));move(3,x,height-140,130,30);move(4,x+138,height-140,130,30);move(5,x+276,height-140,150,30);
      move(40,x,height-100,w,40);move(1,x,height-52,160,32);move(2,width-140,height-52,120,32);return 0;
    }
    if(message==WM_GETMINMAXINFO){auto value=reinterpret_cast<MINMAXINFO*>(lp);value->ptMinTrackSize={ui::dip(window,config->creating?440:840),ui::dip(window,config->creating?250:660)};return 0;}
    if(message==WM_DPICHANGED){auto rect=reinterpret_cast<RECT*>(lp);auto prior=config->face;config->face=ui::font(window);
      for(auto child=GetWindow(window,GW_CHILD);child;child=GetWindow(child,GW_HWNDNEXT)){SendMessageW(child,WM_SETFONT,reinterpret_cast<WPARAM>(config->face),TRUE);ui::control_theme(child);}
      DeleteObject(prior);SetWindowPos(window,nullptr,rect->left,rect->top,rect->right-rect->left,rect->bottom-rect->top,SWP_NOZORDER|SWP_NOACTIVATE);return 0;}
    if(message==WM_CLOSE){DestroyWindow(window);return 0;}if(message==WM_NCDESTROY){config->window=nullptr;DeleteObject(config->face);config->face=nullptr;return DefWindowProcW(window,message,wp,lp);}
    return DefWindowProcW(window,message,wp,lp);
  }
  void show_configuration(bool workspace,bool creating=false){
    const auto chosen=selected(workspace?Workspaces:Clients);const auto id=str(chosen,workspace?"workspaceId":"clientId");if(!creating&&id.empty()){status(ui::tr(L"Select an item to configure."));return;}
    for(auto& existing:configurations)if(existing->window&&existing->id==id&&existing->workspace==workspace&&existing->creating==creating){ShowWindow(existing->window,SW_SHOWNORMAL);SetForegroundWindow(existing->window);return;}
    auto config=std::make_unique<Configuration>();config->owner=this;config->id=id;config->workspace=workspace;config->creating=creating;config->client=workspace?str(selected(Clients),"clientId"):id;
    WNDCLASSW wc{};wc.lpfnWndProc=config_proc;wc.hInstance=branding_module();wc.lpszClassName=L"XenonConfiguration";wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);RegisterClassW(&wc);
    auto handle=CreateWindowExW(WS_EX_CONTROLPARENT,wc.lpszClassName,creating?ui::tr(L"Create workspace"):workspace?ui::tr(L"Configure workspace"):ui::tr(L"Configure client"),WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN,CW_USEDEFAULT,CW_USEDEFAULT,ui::dip(window,creating?600:900),ui::dip(window,creating?290:740),nullptr,nullptr,wc.hInstance,config.get());if(!handle)return;config->face=ui::font(handle);ui::icons(handle);
    auto make=[&](int id,const wchar_t* kind,const wchar_t* name,DWORD style=0){auto c=CreateWindowExW(0,kind,name,WS_CHILD|WS_VISIBLE|ui::styles(kind,style),0,0,10,10,handle,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),wc.hInstance,nullptr);SendMessageW(c,WM_SETFONT,reinterpret_cast<WPARAM>(config->face),TRUE);ui::control_theme(c);return c;};
    make(9,L"STATIC",creating||workspace?ui::tr(L"Workspace name"):ui::tr(L"Client"),0);MoveWindow(config_control(*config,9),ui::dip(handle,20),ui::dip(handle,16),ui::dip(handle,760),ui::dip(handle,24),TRUE);
    make(10,L"EDIT",creating?ui::tr(L"Workspace"):wide(str(chosen,workspace?"displayName":"name")).c_str(),WS_BORDER|WS_TABSTOP|ES_AUTOHSCROLL|(workspace?0:ES_READONLY));
    make(40,L"STATIC",creating?ui::tr(L"A blank tab will open with human ownership."):ui::tr(L"Changes take effect when you choose Save. Unchecked capabilities are read-only."));make(1,L"BUTTON",creating?ui::tr(L"Create workspace"):ui::tr(L"Save"),BS_OWNERDRAW|WS_TABSTOP);make(2,L"BUTTON",ui::tr(L"Close"),BS_OWNERDRAW|WS_TABSTOP);
    if(!creating){config->clients=make(11,L"LISTBOX",L"",WS_BORDER|WS_VSCROLL|WS_TABSTOP|LBS_NOTIFY);make(12,L"STATIC",ui::tr(L"Paired clients"));
      const wchar_t* caps[]{ui::tr(L"Interact with pages and create tabs"),ui::tr(L"Upload approved files"),ui::tr(L"Download files"),ui::tr(L"Use permitted saved accounts")};for(int n=0;n<4;++n)make(20+n,L"BUTTON",caps[n],BS_AUTOCHECKBOX|WS_TABSTOP);
      make(24,L"BUTTON",workspace?ui::tr(L"Allow this client in this workspace"):ui::tr(L"Allow automatic workspace creation"),BS_AUTOCHECKBOX|WS_TABSTOP);
      if(workspace)make(35,L"BUTTON",ui::tr(L"Agents can close tabs in this workspace"),BS_AUTOCHECKBOX|WS_TABSTOP);
      make(29,L"BUTTON",ui::tr(L"Allow all Default passwords"),BS_AUTOCHECKBOX|WS_TABSTOP);
      make(25,L"BUTTON",ui::tr(L"Inherit client files"),BS_AUTOCHECKBOX|WS_TABSTOP);make(26,L"BUTTON",ui::tr(L"Inherit client accounts"),BS_AUTOCHECKBOX|WS_TABSTOP);make(27,L"BUTTON",ui::tr(L"Restrict files to checked items"),BS_AUTOCHECKBOX|WS_TABSTOP);make(28,L"BUTTON",ui::tr(L"Restrict accounts to checked items"),BS_AUTOCHECKBOX|WS_TABSTOP);
      make(32,L"STATIC",ui::tr(L"Concurrent workers"));make(30,L"EDIT",L"4",WS_BORDER|WS_TABSTOP|ES_NUMBER);make(33,L"STATIC",ui::tr(L"Automatic workspaces"));make(31,L"EDIT",L"4",WS_BORDER|WS_TABSTOP|ES_NUMBER);
      for(int n:{25,26,27,28})ShowWindow(config_control(*config,n),workspace?SW_SHOW:SW_HIDE);for(int n:{30,31,32,33})ShowWindow(config_control(*config,n),workspace?SW_HIDE:SW_SHOW);
      make(34,L"STATIC",workspace?ui::tr(L"Available resources · checked items form restrictions when enabled"):ui::tr(L"Resources · check saved accounts to grant them to this client"));
      config->resources=make(13,WC_LISTVIEWW,L"",LVS_REPORT|LVS_SINGLESEL|WS_TABSTOP|WS_BORDER);ListView_SetExtendedListViewStyle(config->resources,LVS_EX_CHECKBOXES|LVS_EX_FULLROWSELECT|LVS_EX_DOUBLEBUFFER);LVCOLUMNW column{};column.mask=LVCF_TEXT|LVCF_WIDTH;column.cx=ui::dip(handle,430);column.pszText=const_cast<LPWSTR>(ui::tr(L"Name / HTTPS origin"));ListView_InsertColumn(config->resources,0,&column);column.cx=ui::dip(handle,90);column.pszText=const_cast<LPWSTR>(ui::tr(L"Type"));ListView_InsertColumn(config->resources,1,&column);
      make(3,L"BUTTON",ui::tr(L"Grant file"),BS_OWNERDRAW|WS_TABSTOP);make(4,L"BUTTON",ui::tr(L"Grant folder"),BS_OWNERDRAW|WS_TABSTOP);make(5,L"BUTTON",ui::tr(L"Revoke selected"),BS_OWNERDRAW|WS_TABSTOP);
      config->client_rows=broker.state()["clients"];int match=0,index=0;for(const auto& client:config->client_rows){auto name=wide(str(client,"name"));SendMessageW(config->clients,LB_ADDSTRING,0,reinterpret_cast<LPARAM>(name.c_str()));if(str(client,"clientId")==config->client)match=index;++index;}SendMessageW(config->clients,LB_SETCURSEL,match,0);if(config->client.empty()&&!config->client_rows.empty())config->client=str(config->client_rows[match],"clientId");load_configuration(*config);
    }
    SendMessageW(handle,WM_SIZE,0,0);ShowWindow(handle,SW_SHOWNORMAL);SetForegroundWindow(handle);configurations.push_back(std::move(config));
  }
  HWND update_window{},update_latest{},update_message{},update_progress{};
  HWND update_check{},update_download{},update_install{},update_cancel{},update_automatic{};
  uint64_t update_shown_revision=~uint64_t{};int update_percent=-1;
  // Automatic checks fetch release metadata only: shortly after start, then
  // every six hours. They never download or install.
  static constexpr ULONGLONG first_update_check=20000,update_check_interval=6ull*60*60*1000;
  ULONGLONG next_update_check{};std::string shown_update_version;
  Impl(Broker& b,CefEngine& e,Vault& v,FilePolicy& f,ExtensionStore& x):broker(b),engine(e),vault(v),files(f),extensions(x){}
  void text_style(HWND control,TextTone tone,HFONT face=nullptr){
    SetPropW(control,TextToneProperty,reinterpret_cast<HANDLE>(static_cast<INT_PTR>(tone)));
    if(face)SendMessageW(control,WM_SETFONT,reinterpret_cast<WPARAM>(face),TRUE);
  }
  void button_style(HWND control,ButtonTone tone=ButtonTone::normal){
    // Keep the native BUTTON window and its keyboard/accessibility behavior.
    // Only its paint is customized, including focus and disabled states.
    auto style=GetWindowLongPtrW(control,GWL_STYLE);
    SetWindowLongPtrW(control,GWL_STYLE,(style&~BS_TYPEMASK)|BS_OWNERDRAW);
    SetPropW(control,ButtonToneProperty,reinterpret_cast<HANDLE>(static_cast<INT_PTR>(tone)));
  }
  void window_icon(HWND target){
    ui::frame(target);
    SendMessageW(target,WM_SETICON,ICON_SMALL,reinterpret_cast<LPARAM>(branding_icon(GetSystemMetrics(SM_CXSMICON))));
    SendMessageW(target,WM_SETICON,ICON_BIG,reinterpret_cast<LPARAM>(branding_icon(GetSystemMetrics(SM_CXICON))));
  }
  RECT content_bounds() const {RECT bounds{};GetClientRect(window,&bounds);return {ui::dip(window,208),ui::dip(window,20),bounds.right-ui::dip(window,20),bounds.bottom-ui::dip(window,20)};}
  void paint_surface(HWND target,HDC dc){RECT bounds{};GetClientRect(target,&bounds);const auto colors=ui::palette();ui::fill(dc,bounds,colors.canvas);
    if(target==window&&font){const int line=ui::dip(window,1);auto panel=content_bounds();ui::rounded(dc,panel,colors.canvas,colors.gray,ui::dip(window,10),line);RECT nav{};GetWindowRect(controls.at(page_button(page)),&nav);MapWindowPoints(nullptr,window,reinterpret_cast<POINT*>(&nav),2);
      RECT bridge{nav.right,nav.top+1,panel.left+line,nav.bottom-1};const auto fill=ui::mix(colors.canvas,ui::hover_background(),ui::hover_fade(controls.at(page_button(page))).value(ui::hover_duration));ui::fill(dc,bridge,fill);
      ui::fill(dc,{bridge.left,bridge.top,bridge.right,bridge.top+line},colors.gray);ui::fill(dc,{bridge.left,bridge.bottom-line,bridge.right,bridge.bottom},colors.gray);
      for(const bool top:{true,false})ui::tab_junction(dc,panel.left,top?bridge.top:bridge.bottom,top,line,ui::dip(window,8),colors.canvas,fill,colors.gray);}
    if(target==login_window)ui::outline(dc,bounds,colors.border,0,1);
    if(target==update_window&&update_percent>=0){RECT track{26,236,bounds.right-26,244};ui::fill(dc,track,ui::palette().border);track.right=track.left+(track.right-track.left)*std::clamp(update_percent,0,100)/100;ui::fill(dc,track,ui::palette().ink);}}
  void draw_button(const DRAWITEMSTRUCT& item){auto face=reinterpret_cast<HFONT>(SendMessageW(item.hwndItem,WM_GETFONT,0,0));const bool active=GetParent(item.hwndItem)==window&&static_cast<int>(item.CtlID)==page_button(page);
    if(!active){ui::button(item,face?face:font);return;}
    ui::buffered(item,[&](const DRAWITEMSTRUCT& item){auto rect=item.rcItem;const auto colors=ui::palette();ui::fill(item.hDC,rect,colors.canvas);InflateRect(&rect,-1,-1);auto shape=rect;shape.right+=ui::dip(window,16);const double hover=ui::hover_amount(item);ui::rounded(item.hDC,shape,ui::mix(colors.canvas,ui::hover_background(),hover),colors.gray,ui::dip(window,8),ui::dip(window,1));if(item.itemState&ODS_FOCUS){auto ring=rect;InflateRect(&ring,-3,-3);ui::focus_mark(item.hDC,ring,item.hwndItem,5);}
      wchar_t caption[128]{};GetWindowTextW(item.hwndItem,caption,128);rect.left+=ui::dip(window,16);ui::text(item.hDC,rect,caption,heading_font,hover>=0.5&&colors.contrast?ui::selection_ink():colors.ink);});}
  bool theme_message(HWND target,UINT message,WPARAM wp,LPARAM lp,LRESULT& result){
    if(message==WM_NCDESTROY){if(auto found=prompt_layouts.find(target);found!=prompt_layouts.end()){DeleteObject(found->second.face);prompt_layouts.erase(found);}return false;}
    if(target!=window&&message==WM_SIZE&&prompt_layouts.contains(target)){resize_prompt(target);result=0;return true;}
    if(target!=window&&message==WM_DPICHANGED&&prompt_layouts.contains(target)){auto rect=reinterpret_cast<RECT*>(lp);SetWindowPos(target,nullptr,rect->left,rect->top,rect->right-rect->left,rect->bottom-rect->top,SWP_NOZORDER|SWP_NOACTIVATE);auto& layout=prompt_layouts.at(target);auto prior=layout.face;layout.face=ui::font(target);for(const auto& [child,bounds]:layout.children)SendMessageW(child,WM_SETFONT,reinterpret_cast<WPARAM>(layout.face),TRUE);DeleteObject(prior);resize_prompt(target);result=0;return true;}
    if(target!=window&&message==WM_GETMINMAXINFO){auto found=prompt_layouts.find(target);if(found!=prompt_layouts.end()){auto value=reinterpret_cast<MINMAXINFO*>(lp);value->ptMinTrackSize={found->second.original.cx+16,found->second.original.cy+40};result=0;return true;}}
    if(ui::list_draw(message,wp,lp,target,result))return true;
    if(message==WM_ERASEBKGND){result=1;return true;}
    // Paint offscreen: hover fades repaint the frame every few milliseconds,
    // and drawing it straight to the screen shows each erase as a flicker.
    if(message==WM_PAINT){PAINTSTRUCT paint{};auto dc=BeginPaint(target,&paint);RECT bounds{};GetClientRect(target,&bounds);auto memory=CreateCompatibleDC(dc);auto bitmap=CreateCompatibleBitmap(dc,std::max<LONG>(1,bounds.right),std::max<LONG>(1,bounds.bottom));
      if(memory&&bitmap){auto old=SelectObject(memory,bitmap);paint_surface(target,memory);BitBlt(dc,paint.rcPaint.left,paint.rcPaint.top,paint.rcPaint.right-paint.rcPaint.left,paint.rcPaint.bottom-paint.rcPaint.top,memory,paint.rcPaint.left,paint.rcPaint.top,SRCCOPY);SelectObject(memory,old);}else paint_surface(target,dc);
      if(bitmap)DeleteObject(bitmap);if(memory)DeleteDC(memory);EndPaint(target,&paint);result=0;return true;}
    if(message==WM_DRAWITEM){const auto item=reinterpret_cast<DRAWITEMSTRUCT*>(lp);if(item&&item->CtlType==ODT_BUTTON){draw_button(*item);result=TRUE;return true;}}
    return ui::ctl_color(message,wp,lp,result);
  }
  static bool update_busy(UpdatePhase phase){return phase==UpdatePhase::checking||phase==UpdatePhase::downloading||phase==UpdatePhase::launching;}
  static void pin_update_module(){
    // Background transfers may outlive the native window. Keep their code
    // loaded until process exit without joining network work on the UI thread.
    HMODULE module{};
    if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,
      reinterpret_cast<LPCWSTR>(&pin_update_module),&module))throw std::runtime_error("Updates could not start.");
  }
  void update_worker(std::function<void(const std::shared_ptr<UpdateState>&)> work){
    const auto state=update_state;
    try{
      pin_update_module();
      std::thread([state,work=std::move(work)]{
        try{work(state);}
        catch(const std::exception& error){
          std::lock_guard lock(state->mutex);if(!state->alive)return;
          state->phase=state->cancel?UpdatePhase::canceled:UpdatePhase::failed;
          state->message=state->cancel?ui::tr8("Canceled. No update was installed."):ui::utf8(ui::error_text(compact(error.what(),300)));++state->revision;
        }catch(...){
          std::lock_guard lock(state->mutex);if(!state->alive)return;
          state->phase=UpdatePhase::failed;state->message=ui::tr8("The update operation could not be completed.");++state->revision;
        }
      }).detach();
    }catch(...){
      std::lock_guard lock(state->mutex);state->phase=UpdatePhase::failed;state->message=ui::tr8("Updates could not start. Try again later.");++state->revision;
    }
  }
  void begin_update_check(){
    {
      std::lock_guard lock(update_state->mutex);if(update_busy(update_state->phase))return;
      update_state->cancel=false;update_state->phase=UpdatePhase::checking;update_state->release.reset();update_state->installer.clear();
      update_state->downloaded=0;update_state->total=0;update_state->message=ui::tr8("Checking for a newer release…");++update_state->revision;
    }
    update_worker([current=std::string(kVersion)](const auto& state){
      auto release=updates::check_for_update(current);
      std::lock_guard lock(state->mutex);if(!state->alive)return;
      if(state->cancel){state->phase=UpdatePhase::canceled;state->message=ui::tr8("Update check canceled.");}
      else if(release){state->release=std::move(release);state->phase=UpdatePhase::available;state->message=ui::tr8("A newer Xenon release is available.");}
      else{state->phase=UpdatePhase::current;state->message=ui::tr8("No newer release is available for this version.");}
      ++state->revision;
    });
    poll_updates();
  }
  void begin_update_download(){
    std::optional<updates::Release> release;
    {
      std::lock_guard lock(update_state->mutex);
      if(update_busy(update_state->phase)||!update_state->release)return;
      release=update_state->release;update_state->cancel=false;update_state->phase=UpdatePhase::downloading;
      update_state->downloaded=0;update_state->total=release->bytes;update_state->message=ui::tr8("Downloading the update installer…");++update_state->revision;
    }
    update_worker([release=std::move(*release)](const auto& state){
      auto path=updates::download_installer(release,[state](uint64_t bytes,uint64_t total){
        std::lock_guard lock(state->mutex);if(!state->alive||state->cancel)return;
        state->downloaded=bytes;state->total=total;++state->revision;
      },state->cancel);
      std::lock_guard lock(state->mutex);if(!state->alive)return;
      if(state->cancel){state->phase=UpdatePhase::canceled;state->message=ui::tr8("Download canceled. No update was installed.");}
      else{state->installer=std::move(path);state->downloaded=release.bytes;state->total=release.bytes;state->phase=UpdatePhase::ready;state->message=ui::tr8("Installer downloaded and verified. Choose Install update when ready.");}
      ++state->revision;
    });
    poll_updates();
  }
  void begin_update_install(){
    std::optional<updates::Release> release;std::filesystem::path installer;
    {
      std::lock_guard lock(update_state->mutex);if(update_state->phase!=UpdatePhase::ready||!update_state->release)return;
      release=update_state->release;installer=update_state->installer;
    }
    if(!update_install_callback){status(ui::tr(L"Update installation is unavailable in this window."));return;}
    if(MessageBoxW(update_window,ui::tr(L"Install the update and exit Xenon?\n\nSave unfinished website work first. Xenon will close its tabs normally and disconnect agents, then open the verified unsigned setup program. Other Xenon instances must also be closed before installation.\n\nSetup upgrades your installed copy in its existing folder. Your saved workspaces and accounts are retained. When setup finishes, open Xenon from the Start menu."),
      ui::tr(L"Install Xenon update"),MB_YESNO|MB_ICONINFORMATION|MB_DEFBUTTON2)!=IDYES)return;
    {
      std::lock_guard lock(update_state->mutex);if(update_state->phase!=UpdatePhase::ready)return;
      update_state->cancel=false;update_state->phase=UpdatePhase::launching;update_state->message=ui::tr8("Rechecking the installer before exiting Xenon…");++update_state->revision;
    }
    update_worker([release=std::move(*release),installer=std::move(installer)](const auto& state){
      if(state->cancel)return;
      auto prepared=updates::prepare_installer(installer,release);
      std::lock_guard lock(state->mutex);if(!state->alive)return;
      state->prepared=std::move(prepared);state->message=ui::tr8("Installer verified. Closing Xenon before starting setup…");++state->revision;
    });
    poll_updates();
  }
  void cancel_update(){
    std::lock_guard lock(update_state->mutex);
    if(update_state->phase==UpdatePhase::checking||update_state->phase==UpdatePhase::downloading){
      update_state->cancel=true;update_state->message=ui::tr8("Canceling the current update operation…");++update_state->revision;
    }
  }
  void close_updates(){
    cancel_update();auto target=std::exchange(update_window,nullptr);
    update_latest=nullptr;update_message=nullptr;update_progress=nullptr;update_check=nullptr;update_download=nullptr;update_install=nullptr;update_cancel=nullptr;update_automatic=nullptr;
    update_shown_revision=~uint64_t{};update_percent=-1;if(target&&IsWindow(target))DestroyWindow(target);
  }
  void poll_updates(){
    std::shared_ptr<updates::InstallerLaunch> prepared;
    {std::lock_guard lock(update_state->mutex);prepared=std::move(update_state->prepared);}
    if(prepared&&update_install_callback){update_install_callback(std::move(prepared));return;}
    if(!update_window)return;
    UpdatePhase phase;std::optional<updates::Release> release;std::string message;uint64_t downloaded{},total{};bool canceling{};
    {
      std::lock_guard lock(update_state->mutex);if(update_shown_revision==update_state->revision)return;
      update_shown_revision=update_state->revision;phase=update_state->phase;release=update_state->release;message=update_state->message;
      downloaded=update_state->downloaded;total=update_state->total;canceling=update_state->cancel;
    }
    const auto latest=release?wide(ui::tr8("Available version: ")+release->version):ui::tr(L"Available version: —");
    SetWindowTextW(update_latest,latest.c_str());SetWindowTextW(update_message,wide(message).c_str());
    std::wstring progress;
    update_percent=-1;
    if(phase==UpdatePhase::downloading||phase==UpdatePhase::ready||phase==UpdatePhase::launching||phase==UpdatePhase::launched){
      const auto decimal_mib=[](uint64_t bytes){return std::to_wstring(bytes/(1024*1024))+L"."+std::to_wstring((bytes%(1024*1024))*10/(1024*1024));};
      progress=ui::tr(L"Downloaded ")+decimal_mib(downloaded)+L" MiB";
      if(total){update_percent=static_cast<int>(std::min(100.0,100.0*static_cast<double>(downloaded)/static_cast<double>(total)));progress+=ui::tr(L" of ")+decimal_mib(total)+L" MiB ("+std::to_wstring(update_percent)+L"%)";}
    }
    SetWindowTextW(update_progress,progress.c_str());
    const bool busy=update_busy(phase);
    EnableWindow(update_check,!busy);EnableWindow(update_download,!busy&&release.has_value()&&phase!=UpdatePhase::ready&&phase!=UpdatePhase::launched);
    EnableWindow(update_install,phase==UpdatePhase::ready);EnableWindow(update_cancel,phase!=UpdatePhase::launching&&(!busy||!canceling));
    SetWindowTextW(update_cancel,busy?ui::tr(L"Cancel"):ui::tr(L"Close"));
    EnableMenuItem(GetSystemMenu(update_window,FALSE),SC_CLOSE,MF_BYCOMMAND|(phase==UpdatePhase::launching?MF_GRAYED:MF_ENABLED));
    RECT bar{26,236,614,244};InvalidateRect(update_window,&bar,TRUE);
  }
  void update_command(int id){
    if(id==1)begin_update_check();else if(id==2)begin_update_download();else if(id==3)begin_update_install();
    else if(id==4){bool busy;{std::lock_guard lock(update_state->mutex);busy=update_busy(update_state->phase);}if(busy){cancel_update();poll_updates();}else close_updates();}
    else if(id==5){const bool enabled=SendMessageW(update_automatic,BM_GETCHECK,0,0)==BST_CHECKED;
      if(!ui::save_automatic_update_checks(enabled)){SendMessageW(update_automatic,BM_SETCHECK,ui::automatic_update_checks?BST_CHECKED:BST_UNCHECKED,0);SetWindowTextW(update_message,ui::tr(L"The update preference could not be saved. Try again."));}}
  }
  static LRESULT CALLBACK update_proc(HWND h,UINT message,WPARAM wp,LPARAM lp){
    auto self=reinterpret_cast<Impl*>(GetWindowLongPtrW(h,GWLP_USERDATA));
    if(message==WM_NCCREATE){self=static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
    if(!self)return DefWindowProcW(h,message,wp,lp);
    LRESULT painted{};if(self->theme_message(h,message,wp,lp,painted))return painted;
    if(message==WM_COMMAND&&HIWORD(wp)==BN_CLICKED){self->update_command(LOWORD(wp));return 0;}
    if(message==WM_CLOSE||(message==WM_KEYDOWN&&wp==VK_ESCAPE)){
      bool launching;{std::lock_guard lock(self->update_state->mutex);launching=self->update_state->phase==UpdatePhase::launching;}
      if(!launching)self->close_updates();return 0;
    }
    if(message==WM_NCDESTROY){SetWindowLongPtrW(h,GWLP_USERDATA,0);return DefWindowProcW(h,message,wp,lp);}
    return DefWindowProcW(h,message,wp,lp);
  }
  void show_updates(){
    if(!update_window){
      WNDCLASSW wc{};wc.lpfnWndProc=update_proc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"XenonUpdates";wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);RegisterClassW(&wc);
      constexpr DWORD style=WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_THICKFRAME|WS_MAXIMIZEBOX|WS_CLIPCHILDREN;
      RECT bounds{0,0,640,450};AdjustWindowRectEx(&bounds,style,FALSE,0);
      RECT owner{};GetWindowRect(window,&owner);MONITORINFO monitor{sizeof(monitor)};GetMonitorInfoW(MonitorFromWindow(window,MONITOR_DEFAULTTONEAREST),&monitor);
      const int width=bounds.right-bounds.left,height=bounds.bottom-bounds.top;
      const int x=std::clamp(owner.left+110,monitor.rcWork.left,std::max(monitor.rcWork.left,monitor.rcWork.right-width));
      const int y=std::clamp(owner.top+70,monitor.rcWork.top,std::max(monitor.rcWork.top,monitor.rcWork.bottom-height));
      update_window=CreateWindowExW(0,wc.lpszClassName,ui::tr(L"Xenon Updates"),style,x,y,width,height,window,nullptr,wc.hInstance,this);
      if(!update_window){status(ui::tr(L"The updates window could not open."));return;}
      window_icon(update_window);
      auto add_update=[&](int id,const wchar_t* type,const wchar_t* caption,int x,int y,int width,int height,DWORD extra=0){
        auto control=CreateWindowExW(0,type,caption,WS_CHILD|WS_VISIBLE|ui::styles(type,extra),x,y,width,height,update_window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),wc.hInstance,nullptr);
        SendMessageW(control,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);
        if(std::wstring(type)==L"BUTTON"){if((extra&BS_TYPEMASK)==BS_AUTOCHECKBOX)ui::control_theme(control);else button_style(control,id==3?ButtonTone::primary:ButtonTone::normal);}
        return control;
      };
      text_style(add_update(0,L"STATIC",ui::tr(L"Xenon  /  Updates"),60,16,252,27),TextTone::brand,heading_font);
      update_automatic=add_update(5,L"BUTTON",ui::tr(L"Check for updates automatically"),367,19,246,24,BS_AUTOCHECKBOX|WS_TABSTOP);
      SendMessageW(update_automatic,BM_SETCHECK,ui::automatic_update_checks?BST_CHECKED:BST_UNCHECKED,0);
      text_style(add_update(0,L"STATIC",wide(ui::tr8("Current version: ")+std::string(kVersion)).c_str(),26,84,588,24),TextTone::heading,heading_font);
      update_latest=add_update(0,L"STATIC",ui::tr(L"Available version: —"),26,117,588,22);
      update_message=add_update(0,L"STATIC",L"",26,155,588,46);
      update_progress=add_update(0,L"STATIC",L"",26,211,588,22);text_style(update_progress,TextTone::muted,small_font);
      text_style(add_update(0,L"STATIC",ui::tr(L"Unsigned alpha software. Downloading does not install it. Install and exit asks for confirmation, then closes Xenon before opening setup."),26,267,588,42),TextTone::muted,small_font);
      text_style(add_update(0,L"STATIC",ui::tr(L"Setup upgrades or installs Xenon for your Windows account. Portable users should launch the installed copy from the Start menu afterward."),26,319,588,42),TextTone::muted,small_font);
      update_check=add_update(1,L"BUTTON",ui::tr(L"Check again"),26,395,124,34,WS_TABSTOP);
      update_download=add_update(2,L"BUTTON",ui::tr(L"Download update"),162,395,152,34,WS_TABSTOP);
      update_install=add_update(3,L"BUTTON",ui::tr(L"Install and exit"),326,395,144,34,WS_TABSTOP);
      update_cancel=add_update(4,L"BUTTON",ui::tr(L"Close"),482,395,132,34,WS_TABSTOP);
      update_shown_revision=~uint64_t{};
    }
    poll_updates();ShowWindow(update_window,SW_SHOWNORMAL);SetForegroundWindow(update_window);
    // Opening Updates refreshes an old or unsuccessful result. A known update
    // and running operations are kept.
    if(refreshable_update_phase())begin_update_check();
  }
  bool refreshable_update_phase() const {
    std::lock_guard lock(update_state->mutex);const auto phase=update_state->phase;
    return phase==UpdatePhase::idle||phase==UpdatePhase::current||phase==UpdatePhase::failed||phase==UpdatePhase::canceled;
  }
  // Background checks follow the saved preference and never replace a known
  // update, a download or an installation.
  void automatic_update_check(){
#if !defined(XENON_TEST_FIXTURE_CERT_SHA256) // Synthetic live suites never contact the release service on their own.
    const auto now=GetTickCount64();
    if(!next_update_check){next_update_check=now+first_update_check;return;}
    if(now<next_update_check)return;
    next_update_check=now+update_check_interval;
    if(ui::automatic_update_checks&&refreshable_update_phase())begin_update_check();
#endif
  }
  std::string available_update() const {
    std::lock_guard lock(update_state->mutex);
    return update_state->release&&update_state->phase!=UpdatePhase::checking?update_state->release->version:std::string{};
  }
  // Controls' update button names an available release.
  void sync_update_button(){
    auto found=controls.find(CheckUpdates);if(found==controls.end())return;
    const auto version=available_update();if(version==shown_update_version)return;shown_update_version=version;
    SetWindowTextW(found->second,version.empty()?ui::tr(L"Check for updates"):ui::format(ui::tr(L"Update to {0}"),{wide(version)}).c_str());
    button_style(found->second,version.empty()?ButtonTone::normal:ButtonTone::primary);InvalidateRect(found->second,nullptr,TRUE);
  }
  void close_login_prompt(bool dismiss){
    auto id=std::exchange(login_candidate,{});auto h=std::exchange(login_window,nullptr);login_accept=nullptr;login_status=nullptr;login_sensitive=nullptr;
    if(dismiss&&!id.empty()){try{vault.dismiss_login(id);}catch(...){}}
    if(h&&IsWindow(h))DestroyWindow(h);
  }
  void clear_login_prompts(){
    close_login_prompt(true);
    for(const auto& notice:login_notices){try{vault.dismiss_login(notice.id);}catch(...){}}
    login_notices.clear();
  }
  void close_autofill(bool dismiss){
    const auto id=str(autofill_offer,"offerId");
    auto h=std::exchange(autofill_window,nullptr);
    autofill_offer=Json::object();autofill_pending=false;autofill_hot=autofill_pressed=autofill_keyboard=-1;autofill_agents.clear();
    if(dismiss&&!id.empty())engine.dismiss_autofill(id);
    if(h&&IsWindow(h))DestroyWindow(h);
  }
  void clear_autofill(){
    close_autofill(true);
    for(const auto& notice:autofill_notices)engine.dismiss_autofill(str(notice.offer,"offerId"));
    autofill_notices.clear();manual_autofill_tabs.clear();
  }
  void notify_autofill(const Json& offer,HWND source){
    const auto id=str(offer,"offerId"),tab=str(offer,"tabId"),origin=str(offer,"origin");
    if(id.empty()||tab.empty()||origin.empty()||!offer.contains("accounts")||!offer["accounts"].is_array())return;
    const bool manual=manual_autofill_tabs.erase(tab)!=0;
    if(id==str(autofill_offer,"offerId"))return;
    if(std::any_of(autofill_notices.begin(),autofill_notices.end(),[&](const auto& notice){return str(notice.offer,"offerId")==id;}))return;
    auto owner=GetAncestor(source,GA_ROOT);DWORD process{};if(owner)GetWindowThreadProcessId(owner,&process);
    if(!owner||process!=GetCurrentProcessId()||autofill_notices.size()>=64){engine.dismiss_autofill(id);return;}
    autofill_notices.push_back({offer,owner,manual});PostMessageW(window,AutofillNotice,0,0);
  }
  Reply autofill_reply(std::string offer_id,std::string tab_id,bool request){
    auto queue=autofill_results;const auto target=window;
    return [queue,target,offer_id=std::move(offer_id),tab_id=std::move(tab_id),request](Json value){
      std::lock_guard lock(queue->mutex);if(!queue->alive)return;
      queue->values.push_back({offer_id,tab_id,request,std::move(value)});PostMessageW(target,AutofillNotice,0,0);
    };
  }
  // Native human UI only: the Controls button and the browser toolbar's key.
  void request_autofill(const std::string& tab){
    if(tab.empty()){status(ui::tr(L"Select the login tab before filling a saved account."));return;}
    if(vault.locked()){status(ui::tr(L"Unlock Windows before using saved accounts."));return;}
    if(manual_autofill_tabs.contains(tab)){status(ui::tr(L"The selected login tab is still being checked…"));return;}
    if(autofill_window&&autofill_pending){status(ui::tr(L"A saved-account fill is already in progress."));return;}
    if(autofill_window&&str(autofill_offer,"tabId")==tab&&engine.autofill_offer_valid(str(autofill_offer,"offerId"))){
      SetWindowPos(autofill_window,HWND_TOP,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW);return;
    }
    if(autofill_window)close_autofill(true);
    manual_autofill_tabs.insert(tab);
    status(ui::tr(L"Checking the selected tab for a supported HTTPS login form…"));
    engine.request_autofill(tab,autofill_reply({},tab,true));
  }
  void request_autofill(){request_autofill(str(selected(Tabs),"tabId"));}
  // The account list mirrors Chromium's autofill dropdown: one row per saved
  // account for this exact origin, then management rows. Rows are native UI;
  // pages cannot click or read them. One click fills without submitting.
  size_t autofill_accounts() const {return autofill_offer.contains("accounts")?autofill_offer["accounts"].size():0;}
  int autofill_row_count() const {return static_cast<int>(autofill_accounts())+2;}
  RECT autofill_row(int index) const {
    RECT client{};GetClientRect(autofill_window,&client);const auto d=[&](int value){return ui::dip(autofill_window,value);};
    const int accounts=static_cast<int>(autofill_accounts());
    if(index<accounts)return {d(4),d(6)+index*d(48),client.right-d(4),d(6)+(index+1)*d(48)};
    const int top=d(6)+accounts*d(48)+d(9)+(index-accounts)*d(36);
    return {d(4),top,client.right-d(4),top+d(36)};
  }
  int autofill_row_at(POINT point) const {for(int n=0;n<autofill_row_count();++n){const auto row=autofill_row(n);if(PtInRect(&row,point))return n;}return -1;}
  void autofill_activate(int row){
    if(autofill_pending||row<0||row>=autofill_row_count())return;
    const auto offer=str(autofill_offer,"offerId"),tab=str(autofill_offer,"tabId"),origin=str(autofill_offer,"origin");
    const int accounts=static_cast<int>(autofill_accounts());
    if(row>=accounts){
      close_autofill(true);
      if(row==accounts+1)status(ui::tr(L"Agents allowed Default passwords can sign in with Default accounts without seeing the password. For a Sensitive account, select the client in Clients, then choose Grant to client or Grant in workspace."));
      show_section(2,origin);return;
    }
    if(vault.locked()||!engine.autofill_offer_valid(offer)){close_autofill(true);status(ui::tr(L"That login page changed. Open saved accounts again on the current login form."));return;}
    const auto account=str(autofill_offer["accounts"][static_cast<size_t>(row)],"accountId");
    if(account.empty())return;
    autofill_pending=true;autofill_keyboard=row;InvalidateRect(autofill_window,nullptr,FALSE);
    try{engine.fill_saved_account(offer,account,autofill_reply(offer,tab,false));}
    catch(...){close_autofill(true);status(ui::tr(L"Filling could not be confirmed. Check the login page before trying again."));}
  }
  void paint_autofill(HDC dc){
    RECT client{};GetClientRect(autofill_window,&client);const auto colors=ui::palette();const auto d=[&](int value){return ui::dip(autofill_window,value);};
    ui::fill(dc,client,colors.surface);
    auto outline=client;ui::outline(dc,outline,colors.border,0,1);
    const auto& accounts=autofill_offer["accounts"];const int count=static_cast<int>(accounts.size());
    for(int n=0;n<autofill_row_count();++n){
      auto row=autofill_row(n);const bool active=n==autofill_hot||n==autofill_keyboard;
      if(active&&!autofill_pending){auto highlight=row;ui::rounded(dc,highlight,ui::hover_background(),ui::hover_background(),d(6));}
      const auto ink=active&&colors.contrast&&!autofill_pending?ui::selection_ink():colors.ink;
      if(n<count){
        const auto& account=accounts[static_cast<size_t>(n)];auto label=str(account,"label");if(label.empty())label=ui::tr8("Saved account");
        RECT glyph{row.left+d(6),row.top,row.left+d(34),row.bottom};ui::icon(dc,glyph,ui::Icon::key,colors.muted,autofill_window);
        RECT title{row.left+d(42),row.top+d(6),row.right-d(10),row.top+d(26)};
        ui::text(dc,title,autofill_pending&&n==autofill_keyboard?ui::tr(L"Filling…"):wide(compact(label,100)),font,ink);
        RECT detail{row.left+d(42),row.top+d(25),row.right-d(10),row.bottom-d(4)};
        const auto agents=static_cast<size_t>(n)<autofill_agents.size()?autofill_agents[static_cast<size_t>(n)]:std::wstring{};
        ui::text(dc,detail,agents.empty()?ui::tr(L"Agents: no access"):ui::format(ui::tr(L"Agents: {0}"),{agents}),small_font,colors.muted);
      }else{
        if(n==count){RECT separator{client.left+d(12),row.top-d(5),client.right-d(12),row.top-d(4)};ui::fill(dc,separator,colors.border);}
        RECT glyph{row.left+d(6),row.top,row.left+d(34),row.bottom};ui::icon(dc,glyph,n==count?ui::Icon::key:ui::Icon::controls,colors.muted,autofill_window);
        RECT caption{row.left+d(42),row.top,row.right-d(10),row.bottom};
        ui::text(dc,caption,n==count?ui::tr(L"Manage passwords…"):ui::tr(L"Agent access…"),font,ink);
      }
    }
  }
  static LRESULT CALLBACK autofill_proc(HWND h,UINT message,WPARAM wp,LPARAM lp){
    auto self=reinterpret_cast<Impl*>(GetWindowLongPtrW(h,GWLP_USERDATA));
    if(message==WM_NCCREATE){self=static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
    if(!self||self->autofill_window!=h){if(message==WM_PAINT){PAINTSTRUCT paint{};BeginPaint(h,&paint);EndPaint(h,&paint);return 0;}return DefWindowProcW(h,message,wp,lp);}
    try{
      switch(message){
        // The page keeps keyboard focus, as in Chromium's autofill dropdown.
        case WM_MOUSEACTIVATE:return MA_NOACTIVATE;
        case WM_ERASEBKGND:return 1;
        case WM_PAINT:{PAINTSTRUCT paint{};auto dc=BeginPaint(h,&paint);RECT bounds{};GetClientRect(h,&bounds);auto memory=CreateCompatibleDC(dc);auto bitmap=CreateCompatibleBitmap(dc,std::max<LONG>(1,bounds.right),std::max<LONG>(1,bounds.bottom));
          if(memory&&bitmap){auto old=SelectObject(memory,bitmap);self->paint_autofill(memory);BitBlt(dc,0,0,bounds.right,bounds.bottom,memory,0,0,SRCCOPY);SelectObject(memory,old);}else self->paint_autofill(dc);
          if(bitmap)DeleteObject(bitmap);if(memory)DeleteDC(memory);EndPaint(h,&paint);return 0;}
        case WM_SETCURSOR:if(LOWORD(lp)==HTCLIENT){SetCursor(LoadCursorW(nullptr,self->autofill_pending?IDC_WAIT:IDC_HAND));return TRUE;}break;
        case WM_MOUSEMOVE:{const auto row=self->autofill_row_at({GET_X_LPARAM(lp),GET_Y_LPARAM(lp)});if(row!=self->autofill_hot){self->autofill_hot=row;self->autofill_keyboard=-1;InvalidateRect(h,nullptr,FALSE);}
          TRACKMOUSEEVENT track{sizeof(track),TME_LEAVE,h,0};TrackMouseEvent(&track);return 0;}
        case WM_MOUSELEAVE:if(self->autofill_hot>=0){self->autofill_hot=-1;InvalidateRect(h,nullptr,FALSE);}return 0;
        case WM_LBUTTONDOWN:self->autofill_pressed=self->autofill_row_at({GET_X_LPARAM(lp),GET_Y_LPARAM(lp)});return 0;
        case WM_LBUTTONUP:{const auto row=self->autofill_row_at({GET_X_LPARAM(lp),GET_Y_LPARAM(lp)});const auto pressed=std::exchange(self->autofill_pressed,-1);
          // Ignore a click that began before the list appeared under the pointer.
          if(row>=0&&row==pressed&&GetTickCount64()-self->autofill_shown>=500)self->autofill_activate(row);return 0;}
        case WM_TIMER:if(wp==1){const auto owner=GetWindow(h,GW_OWNER);const auto foreground=GetAncestor(GetForegroundWindow(),GA_ROOT);
            if(!self->autofill_pending&&(!engine_valid(*self)||!IsWindow(owner)||!IsWindowVisible(owner)||IsIconic(owner)||(foreground!=owner&&foreground!=h))){self->close_autofill(true);PostMessageW(self->window,AutofillNotice,0,0);}}return 0;
        case WM_CLOSE:if(!self->autofill_pending){self->close_autofill(true);PostMessageW(self->window,AutofillNotice,0,0);}return 0;
        case WM_DESTROY:{KillTimer(h,1);const auto id=str(self->autofill_offer,"offerId");self->autofill_window=nullptr;self->autofill_offer=Json::object();self->autofill_pending=false;self->autofill_agents.clear();
          if(!id.empty())self->engine.dismiss_autofill(id);PostMessageW(self->window,AutofillNotice,0,0);return 0;}
      }
    }catch(...){}
    return DefWindowProcW(h,message,wp,lp);
  }
  static bool engine_valid(Impl& self){return !self.vault.locked()&&self.engine.autofill_offer_valid(str(self.autofill_offer,"offerId"));}
  // Clients that can use each offered account in the offer's workspace, by an
  // individual or Default-group grant, as the broker evaluates it. Grants are
  // native decisions; agents receive an opaque handle, never the secret.
  std::vector<std::wstring> account_agents(const Json& offer){
    std::vector<std::wstring> result;const auto state=broker.state();std::map<std::string,std::string> names;
    for(const auto& client:state["clients"])names[str(client,"clientId")]=str(client,"name");
    const auto workspace=str(offer,"workspaceId");
    for(const auto& account:offer["accounts"]){
      std::set<std::string> granted;
      for(const auto& client:broker.account_clients(workspace,str(account,"accountId")))if(names.contains(client))granted.insert(names[client]);
      std::string joined;for(const auto& name:granted){if(!joined.empty())joined+=", ";joined+=name;}
      result.push_back(wide(compact(joined,80)));
    }
    return result;
  }
  void show_autofill(const Json& offer,HWND owner){
    WNDCLASSW wc{};wc.style=CS_DROPSHADOW;wc.lpfnWndProc=autofill_proc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"XenonFillSavedAccount";wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);RegisterClassW(&wc);
    autofill_offer=offer;autofill_pending=false;autofill_hot=autofill_pressed=autofill_keyboard=-1;autofill_agents=account_agents(offer);
    const auto d=[&](int value){return ui::dip(owner,value);};
    const int accounts=static_cast<int>(offer["accounts"].size());
    const int height=d(6)+accounts*d(48)+d(9)+2*d(36)+d(6);
    RECT anchor{};GetWindowRect(owner,&anchor);bool fielded=false;
    if(const auto value=offer.find("anchor");value!=offer.end()&&value->is_array()&&value->size()==4&&std::all_of(value->begin(),value->end(),[](const Json& n){return n.is_number_integer();})){
      anchor={(*value)[0].get<LONG>(),(*value)[1].get<LONG>(),(*value)[2].get<LONG>(),(*value)[3].get<LONG>()};fielded=anchor.right>anchor.left&&anchor.bottom>anchor.top;
    }
    MONITORINFO monitor{sizeof(monitor)};GetMonitorInfoW(MonitorFromRect(&anchor,MONITOR_DEFAULTTONEAREST),&monitor);
    const int width=std::clamp(fielded?static_cast<int>(anchor.right-anchor.left):d(360),d(320),d(440));
    int x=fielded?anchor.left:anchor.right-width-d(24),y=fielded?anchor.bottom+d(2):anchor.top+d(96);
    if(fielded&&y+height>monitor.rcWork.bottom&&anchor.top-height-d(2)>=monitor.rcWork.top)y=anchor.top-height-d(2);
    x=std::clamp(x,static_cast<int>(monitor.rcWork.left),std::max(static_cast<int>(monitor.rcWork.left),static_cast<int>(monitor.rcWork.right)-width));
    y=std::clamp(y,static_cast<int>(monitor.rcWork.top),std::max(static_cast<int>(monitor.rcWork.top),static_cast<int>(monitor.rcWork.bottom)-height));
    autofill_window=CreateWindowExW(WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,wc.lpszClassName,ui::tr(L"Saved accounts"),WS_POPUP,x,y,width,height,owner,nullptr,wc.hInstance,this);
    if(!autofill_window){engine.dismiss_autofill(str(offer,"offerId"));autofill_offer=Json::object();return;}
    ui::frame(autofill_window);ui::popup_corners(autofill_window);
    autofill_shown=GetTickCount64();SetTimer(autofill_window,1,100,nullptr);
    SetWindowPos(autofill_window,HWND_TOP,x,y,width,height,SWP_NOACTIVATE|SWP_NOOWNERZORDER|SWP_SHOWWINDOW);
  }
  // Keys typed into the page while the list is open, as in Chromium: arrows
  // move, Enter fills the highlighted account, Escape closes. Other typing
  // closes the list and reaches the page normally.
  bool autofill_key(const MSG& message){
    if(!autofill_window||message.message!=WM_KEYDOWN||GetAncestor(message.hwnd,GA_ROOT)!=GetWindow(autofill_window,GW_OWNER))return false;
    if(autofill_pending)return message.wParam==VK_RETURN||message.wParam==VK_UP||message.wParam==VK_DOWN;
    const int count=autofill_row_count();
    if(message.wParam==VK_DOWN||message.wParam==VK_UP){const int current=autofill_keyboard>=0?autofill_keyboard:autofill_hot;
      autofill_keyboard=current<0?(message.wParam==VK_DOWN?0:count-1):(current+(message.wParam==VK_DOWN?1:count-1))%count;autofill_hot=-1;InvalidateRect(autofill_window,nullptr,FALSE);return true;}
    if(message.wParam==VK_RETURN&&autofill_keyboard>=0){autofill_activate(autofill_keyboard);return true;}
    if(message.wParam==VK_ESCAPE){close_autofill(true);return true;}
    if(message.wParam==VK_SHIFT||message.wParam==VK_CONTROL||message.wParam==VK_MENU)return false;
    close_autofill(true);return false;
  }
  void poll_autofill(){
    try{
      std::deque<AutofillResult> results;
      {std::lock_guard lock(autofill_results->mutex);results.swap(autofill_results->values);}
      for(const auto& outcome:results){
        const bool ok=outcome.value.value("ok",false);
        if(outcome.request){
          // Success may be delivered before its native notice. Keep the manual
          // marker until notify_autofill consumes it, whichever arrives first.
          if(!ok){manual_autofill_tabs.erase(outcome.tab_id);status(ui::tr(L"Saved-account fill is unavailable for this tab. Use an HTTPS login form with an account saved for this exact website."));
            // The toolbar key on a page without a fillable form opens this
            // site's saved accounts instead, as Chromium's key bubble does.
            if(toolbar_autofill_tabs.erase(outcome.tab_id)){std::string origin;for(const auto& tab:engine.native_tabs())if(str(tab,"tabId")==outcome.tab_id)origin=Vault::normalize_https_origin(str(tab,"url")).value_or(std::string{});show_section(2,origin);}}
          else toolbar_autofill_tabs.erase(outcome.tab_id);
        }else{
          if(outcome.offer_id==str(autofill_offer,"offerId"))close_autofill(false);
          const auto phase=str(outcome.value.value("result",Json::object()),"phase");
          if(!ok)status(ui::tr(L"Filling could not be confirmed. Check the login page before trying again."));
          else if(phase=="username")status(ui::tr(L"Saved username filled. Continue on the website, then use Fill saved account again at the password step."));
          else if(phase=="password")status(ui::tr(L"Saved password filled without submitting. Return to the login tab to continue signing in."));
          else status(ui::tr(L"Saved account filled without submitting. Return to the login tab to continue signing in."));
        }
      }
      if(vault.locked()){clear_autofill();return;}
      if(autofill_window){
        // A fill consumes its offer before its asynchronous completion arrives.
        // Keep the list until then; lock/owner destruction still close.
        if(!autofill_pending&&!engine.autofill_offer_valid(str(autofill_offer,"offerId")))close_autofill(false);
        else return;
      }
      for(auto notice=autofill_notices.begin();notice!=autofill_notices.end();){
        if(!IsWindow(notice->owner)||!engine.autofill_offer_valid(str(notice->offer,"offerId"))){engine.dismiss_autofill(str(notice->offer,"offerId"));notice=autofill_notices.erase(notice);}else ++notice;
      }
      if(physical_input_held())return;
      const auto foreground=GetAncestor(GetForegroundWindow(),GA_ROOT);
      for(auto notice=autofill_notices.begin();notice!=autofill_notices.end();++notice){
        if(IsIconic(notice->owner)||(!notice->manual&&notice->owner!=foreground))continue;
        const auto offer=notice->offer;const auto owner=notice->owner;autofill_notices.erase(notice);show_autofill(offer,owner);break;
      }
    }catch(...){clear_autofill();status(ui::tr(L"Saved-account filling is temporarily unavailable."));}
  }
  void notify_login(const std::string& id,HWND source){
    if(id.empty()||id==login_candidate||std::any_of(login_notices.begin(),login_notices.end(),[&](const auto& notice){return notice.id==id;}))return;
    auto owner=GetAncestor(source,GA_ROOT);DWORD process{};if(owner)GetWindowThreadProcessId(owner,&process);
    if(!owner||process!=GetCurrentProcessId()||login_notices.size()>=64){vault.dismiss_login(id);return;}
    login_notices.push_back({id,owner});PostMessageW(window,LoginNotice,0,0);
  }
  static bool physical_input_held(){
    for(int key=1;key<256;++key)if(GetAsyncKeyState(key)&0x8000)return true;
    return false;
  }
  void notify_dialog(const std::string& tab_id){
    dialog_notices.notify(tab_id);PostMessageW(window,DialogNotice,0,0);
  }
  void poll_dialog_notices(){
    // OnJSDialog itself never enters the broker. This runs from a posted
    // native message or timer, after CEF and broker dispatch have returned.
    try{
      const auto notice=dialog_notices.take(broker.state(),engine.native_dialogs(),physical_input_held());
      if(!notice)return;
      const auto state=broker.state();std::string workspace;for(const auto& tab:state["tabs"])if(str(tab,"tabId")==notice->tab_id)workspace=str(tab,"workspaceId");for(size_t n=0;n<rows[Workspaces].size();++n)if(str(rows[Workspaces][n],"workspaceId")==workspace)SendMessageW(controls.at(Workspaces),LB_SETCURSEL,n,0);
      page=1;layout_main();refresh();
      auto& tabs=rows[Tabs];
      for(size_t i=0;i<tabs.size();++i)if(str(tabs[i],"tabId")==notice->tab_id){
        ListView_SetItemState(controls.at(Tabs),i,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);ListView_EnsureVisible(controls.at(Tabs),i,FALSE);
        SetWindowTextW(controls.at(DialogText),L"");
        const auto origin=notice->origin.empty()?ui::tr8("unknown origin"):notice->origin;
        status(wide((notice->protected_auth?ui::tr8("Protected authentication. "):"")+std::string(ui::tr8("Website "))+ui::tr8(notice->type.c_str())+ui::tr8(" from ")+origin+ui::tr8(" in the selected tab. Review its message above, then Accept dialog or Dismiss. Prompt response goes to the website.")));
        // Surface the pending human dialog without stealing keyboard focus or
        // interrupting another tab with a modal Chromium dialog.
        ShowWindow(window,SW_SHOWNOACTIVATE);
        SetWindowPos(window,HWND_TOP,0,0,0,0,SWP_NOMOVE|SWP_NOSIZE|SWP_NOACTIVATE|SWP_SHOWWINDOW);
        return;
      }
    }catch(const std::exception&){}
  }
  void login_command(int id){
    if(id==2){close_login_prompt(true);PostMessageW(window,LoginNotice,0,0);return;}
    if(id!=1||login_candidate.empty())return;
    // This handler exists only in this owned native window. No page or MCP
    // command is connected to confirmation, and no plaintext is fetched here.
    try{
      if(vault.locked()){clear_login_prompts();return;}
      // New accounts join Default unless the person ticked Sensitive. An
      // update has no checkbox; the vault keeps the account's group.
      const auto group=login_sensitive&&SendMessageW(login_sensitive,BM_GETCHECK,0,0)==BST_CHECKED?AccountGroup::sensitive:AccountGroup::default_group;
      auto result=vault.accept_login(login_candidate,{},group);
      if(result.value("ok",false)){
        const bool updated=str(result.value("result",Json::object()),"status")=="updated";
        close_login_prompt(false);status(updated?ui::tr(L"Saved password updated in Xenon."):ui::tr(L"Password saved in Xenon."));refresh();PostMessageW(window,LoginNotice,0,0);
      }else{
        EnableWindow(login_accept,FALSE);
        SetWindowTextW(login_status,ui::tr(L"This login could not be saved. Close this prompt and try the login again."));
      }
    }catch(...){if(login_status)SetWindowTextW(login_status,ui::tr(L"The login could not be saved. No password details were displayed or logged."));}
  }
  static LRESULT CALLBACK login_proc(HWND h,UINT message,WPARAM wp,LPARAM lp){
    auto self=reinterpret_cast<Impl*>(GetWindowLongPtrW(h,GWLP_USERDATA));
    if(message==WM_NCCREATE){self=static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
    if(!self)return DefWindowProcW(h,message,wp,lp);
    LRESULT painted{};if(self->theme_message(h,message,wp,lp,painted))return painted;
    if(message==WM_COMMAND&&HIWORD(wp)==BN_CLICKED){self->login_command(LOWORD(wp));return 0;}
    if(message==WM_CLOSE){self->close_login_prompt(true);PostMessageW(self->window,LoginNotice,0,0);return 0;}
    if(message==WM_KEYDOWN&&wp==VK_ESCAPE){self->close_login_prompt(true);PostMessageW(self->window,LoginNotice,0,0);return 0;}
    if(message==WM_DESTROY&&self->login_window==h){
      // An owned popup also disappears if its Chromium owner is destroyed.
      auto id=std::exchange(self->login_candidate,{});self->login_window=nullptr;self->login_accept=nullptr;self->login_status=nullptr;self->login_sensitive=nullptr;
      if(!id.empty()){try{self->vault.dismiss_login(id);}catch(...){}}
      PostMessageW(self->window,LoginNotice,0,0);return 0;
    }
    return DefWindowProcW(h,message,wp,lp);
  }
  // A Chromium-style bubble under the toolbar's key button. It never takes
  // focus when shown; Save/Update stays an explicit native click.
  void show_login_prompt(const PendingCredential& candidate,HWND owner){
    WNDCLASSW wc{};wc.style=CS_DROPSHADOW;wc.lpfnWndProc=login_proc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"XenonSavePassword";wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);RegisterClassW(&wc);
    const auto d=[&](int value){return ui::dip(owner,value);};
    // A new account offers a Sensitive checkbox; an update keeps its group.
    const int offset=candidate.update?0:26,width=d(372),height=d(236+offset);
    RECT source{};GetWindowRect(owner,&source);int x=source.right-width-d(14),y=source.top+d(52);
    if(const auto key=GetDlgItem(owner,ui::password_anchor_id);key&&IsWindowVisible(key)){RECT anchor{};GetWindowRect(key,&anchor);x=anchor.right-width+d(8);y=anchor.bottom+d(6);}
    MONITORINFO monitor{sizeof(monitor)};GetMonitorInfoW(MonitorFromWindow(owner,MONITOR_DEFAULTTONEAREST),&monitor);
    x=std::clamp(x,static_cast<int>(monitor.rcWork.left),std::max(static_cast<int>(monitor.rcWork.left),static_cast<int>(monitor.rcWork.right)-width));
    y=std::clamp(y,static_cast<int>(monitor.rcWork.top),std::max(static_cast<int>(monitor.rcWork.top),static_cast<int>(monitor.rcWork.bottom)-height));
    login_candidate=candidate.candidate_id;
    login_window=CreateWindowExW(WS_EX_TOOLWINDOW,wc.lpszClassName,candidate.update?ui::tr(L"Update saved password?"):ui::tr(L"Save password in Xenon?"),WS_POPUP|WS_CLIPCHILDREN,x,y,width,height,owner,nullptr,wc.hInstance,this);
    if(!login_window){vault.dismiss_login(login_candidate);login_candidate.clear();return;}
    window_icon(login_window);ui::popup_corners(login_window);
    auto add=[&](int id,const wchar_t* type,const wchar_t* title,int x,int y,int w,int h,DWORD extra=0){
      auto c=CreateWindowExW(0,type,title,WS_CHILD|WS_VISIBLE|ui::styles(type,extra),d(x),d(y),d(w),d(h),login_window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),wc.hInstance,nullptr);SendMessageW(c,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);ui::control_theme(c);if(std::wstring(type)==L"BUTTON")button_style(c,id==1?ButtonTone::primary:ButtonTone::normal);return c;
    };
    text_style(add(0,L"STATIC",candidate.update?ui::tr(L"Update password?"):ui::tr(L"Save password?"),20,16,330,26),TextTone::heading,heading_font);
    auto origin=wide(candidate.origin);text_style(add(10,L"STATIC",origin.c_str(),20,44,330,20,SS_ENDELLIPSIS|SS_NOPREFIX),TextTone::muted,small_font);
    text_style(add(0,L"STATIC",ui::tr(L"Username"),20,76,96,20),TextTone::muted,small_font);add(0,L"STATIC",wide(candidate.username_label).c_str(),120,76,230,20,SS_ENDELLIPSIS|SS_NOPREFIX);
    text_style(add(0,L"STATIC",ui::tr(L"Password"),20,100,96,20),TextTone::muted,small_font);add(0,L"STATIC",L"••••••••",120,100,230,20);
    if(!candidate.update){
      // Not routed through add(): button_style would turn the checkbox into a push button.
      login_sensitive=CreateWindowExW(0,L"BUTTON",ui::tr(L"Sensitive: agents need an individual grant"),WS_CHILD|WS_VISIBLE|WS_TABSTOP|BS_AUTOCHECKBOX,d(20),d(126),d(332),d(22),login_window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(3)),wc.hInstance,nullptr);
      SendMessageW(login_sensitive,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);ui::control_theme(login_sensitive);
    }
    text_style(add(0,L"STATIC",candidate.update?ui::tr(L"Update only if this password is correct. The account keeps its current Default or Sensitive group."):ui::tr(L"Save only if this password is correct. Unless marked sensitive, agents allowed Default passwords can use it."),20,130+offset,332,36),TextTone::muted,small_font);
    login_status=add(0,L"STATIC",L"",20,172+offset,140,48);text_style(login_status,TextTone::status,small_font);
    login_accept=add(1,L"BUTTON",candidate.update?ui::tr(L"Update"):ui::tr(L"Save"),168,186+offset,88,32,WS_TABSTOP|BS_PUSHBUTTON);
    add(2,L"BUTTON",ui::tr(L"Not now"),264,186+offset,88,32,WS_TABSTOP|BS_PUSHBUTTON);
    // Appearance changes neither browser focus nor agent ownership. Clicking a
    // native button later is an explicit human action.
    remember_prompt(login_window);
    SetWindowPos(login_window,HWND_TOP,x,y,width,height,SWP_NOACTIVATE|SWP_NOOWNERZORDER|SWP_SHOWWINDOW);
    ShowWindow(login_window,SW_SHOWNOACTIVATE);
  }
  void poll_login_prompts(){
    try{
      if(vault.locked()){clear_login_prompts();return;}
      const auto pending=vault.pending_logins();
      const auto find=[&](const std::string& id){return std::find_if(pending.begin(),pending.end(),[&](const auto& p){return p.candidate_id==id;});};
      if(login_window){if(find(login_candidate)==pending.end())close_login_prompt(false);else return;}
      for(auto it=login_notices.begin();it!=login_notices.end();){
        if(find(it->id)==pending.end()||!IsWindow(it->owner)){vault.dismiss_login(it->id);it=login_notices.erase(it);}else ++it;
      }
      if(physical_input_held())return;
      const auto foreground=GetAncestor(GetForegroundWindow(),GA_ROOT);
      for(auto it=login_notices.begin();it!=login_notices.end();++it){
        if(IsIconic(it->owner)||it->owner!=foreground)continue;
        const auto candidate=find(it->id);const auto owner=it->owner;login_notices.erase(it);
        if(candidate!=pending.end())show_login_prompt(*candidate,owner);
        break;
      }
    }catch(...){clear_login_prompts();}
  }
  HWND add(int id,const wchar_t* type,const wchar_t* title,int x,int y,int w,int h,DWORD style=0){
    HWND c=CreateWindowExW(0,type,title,WS_CHILD|WS_VISIBLE|ui::styles(type,style),x,y,w,h,window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),GetModuleHandleW(nullptr),nullptr);
    SendMessageW(c,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);controls[id]=c;placements.push_back({c,{x,y,x+w,y+h},building_page});ui::control_theme(c);return c;
  }
  HWND label(const wchar_t* text,int x,int y,int w,TextTone tone=TextTone::normal){auto c=add(0,L"STATIC",text,x,y,w,20);text_style(c,tone,tone==TextTone::heading?heading_font:tone==TextTone::muted?small_font:font);return c;}
  void button(int id,const wchar_t* text,int x,int y,int w=125,ButtonTone tone=ButtonTone::normal){button_style(add(id,L"BUTTON",text,x,y,w,28,WS_TABSTOP|BS_PUSHBUTTON),tone);}
  std::string text(int id){auto c=controls.at(id);int n=GetWindowTextLengthW(c);std::wstring s(n+1,L'\0');GetWindowTextW(c,s.data(),n+1);s.resize(n);auto value=utf8(s);SecureZeroMemory(s.data(),s.size()*sizeof(wchar_t));return value;}
  Json selected(int id){int n=id==Tabs?ListView_GetNextItem(controls.at(id),-1,LVNI_SELECTED):static_cast<int>(SendMessageW(controls.at(id),LB_GETCURSEL,0,0));if(n<0||static_cast<size_t>(n)>=rows[id].size())return Json::object();return rows[id][n];}
  void status(const std::wstring& s){SetWindowTextW(controls.at(Status),s.c_str());}
  void result(const Json& r){if(r.value("ok",false))status(ui::tr(L"Done."));else status(ui::error_text(str(r.value("error",Json::object()),"message")));}
  void list(int id,const Json& values,const char* key,std::function<std::string(const Json&)> render){
    auto old=selected(id);auto old_id=str(old,key);auto c=controls.at(id);
    std::vector<Json> next;for(const auto& value:values)next.push_back(value);
    if(rows[id]==next)return;
    if(id==Tabs){ListView_DeleteAllItems(c);rows[id]=std::move(next);int match=0;for(size_t n=0;n<rows[id].size();++n){const auto& row=rows[id][n];auto title=wide(str(row,"title"));LVITEMW item{};item.mask=LVIF_TEXT;item.iItem=static_cast<int>(n);item.pszText=title.data();ListView_InsertItem(c,&item);auto agent=wide(str(row,"ownerDisplay"));ListView_SetItemText(c,n,1,agent.data());auto state=wide(row.value("agentAvailable",false)&&row.value("humanPaused",false)?ui::tr8("Paused for human"):row.value("protected",false)?ui::tr8("Protected authentication"):row.contains("dialog")?ui::tr8("Website dialog"):str(row,"ownerSessionId")=="human"?ui::tr8("Human control"):str(row,"ownerSessionId").empty()?ui::tr8("No agent"):row.value("agentAvailable",false)?ui::tr8("Agent control"):ui::tr8("Agent unavailable"));ListView_SetItemText(c,n,2,state.data());auto tab=wide(str(row,"tabId"));ListView_SetItemText(c,n,3,tab.data());if(str(row,key)==old_id)match=static_cast<int>(n);}ListView_SetItemState(c,match,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);return;}
    SendMessageW(c,WM_SETREDRAW,FALSE,0);SendMessageW(c,LB_RESETCONTENT,0,0);rows[id]=std::move(next);
    int match=-1;for(size_t i=0;i<rows[id].size();++i){auto s=wide(render(rows[id][i]));SendMessageW(c,LB_ADDSTRING,0,reinterpret_cast<LPARAM>(s.c_str()));if(str(rows[id][i],key)==old_id)match=static_cast<int>(i);}
    if(match<0&&!rows[id].empty())match=0;SendMessageW(c,LB_SETCURSEL,match,0);SendMessageW(c,WM_SETREDRAW,TRUE,0);InvalidateRect(c,nullptr,TRUE);
  }
  std::function<void(const std::string&)> open_agent_tab;
  std::wstring pipe_name;
  bool setup_available{};
  std::string setup_nonce, setup_request, setup_workspace;
  void update_setup_command(){
    wchar_t module[32768]{};
    const auto count=GetModuleFileNameW(nullptr,module,32768);
    const bool toml=SendMessageW(controls.at(SetupFormat),LB_GETCURSEL,0,0)==1;
    std::wstring value;
    try{
      if(count&&count<32768)value=setup::command(std::filesystem::path(module).parent_path(),setup_nonce,toml);
    }catch(const std::filesystem::filesystem_error&){}
    if(!value.empty())value+=L" --pipe "+setup::quote(L"\\\\.\\pipe\\"+pipe_name);
    setup_available=!value.empty();
    SetWindowTextW(controls.at(SetupCommand),value.empty()?ui::tr(L"Adapter or Node runtime missing. Check your installation."):value.c_str());
  }
  void start_setup(){
    setup_nonce=local_security::random_hex(6);
    setup_request.clear();setup_workspace.clear();
    SendMessageW(controls.at(SetupAccess),LB_SETCURSEL,0,0);
    update_setup_command();
  }
  void refresh_setup(const Json& state){
    if(setup_nonce.empty())start_setup();
    const auto name="Xenon host "+setup_nonce;
    const bool approved=!setup_workspace.empty();
    setup_request=approved?"":setup::pending_request(state.at("pairings"),name);
    const auto message=approved?ui::tr(L"Approved. Check PowerShell for the host entry."):
      setup_request.empty()?ui::tr(L"Waiting for the pairing command…"):ui::tr(L"Request received. Approve only if you ran the command.");
    const auto line=wide(name)+L"   ·   "+message;
    SetWindowTextW(controls.at(SetupState),line.c_str());
    EnableWindow(controls.at(SetupApprove),!setup_request.empty());
    EnableWindow(controls.at(SetupDeny),!setup_request.empty());
    EnableWindow(controls.at(SetupAccess),!approved);
    EnableWindow(controls.at(SetupFormat),!approved&&setup_request.empty());
    EnableWindow(controls.at(SetupCopy),!approved&&setup_available&&setup_request.empty());
    EnableWindow(controls.at(SetupOpen),approved);
  }
  void setup_action(int id){
    if(id==SetupRestart){start_setup();return;}
    if(id==SetupCopy){
      auto edit=controls.at(SetupCommand);
      SendMessageW(edit,EM_SETSEL,0,-1);SendMessageW(edit,WM_COPY,0,0);
      SetFocus(edit);return;
    }
    if(id==SetupDeny){broker.deny_pairing(setup_request);return;}
    if(id==SetupApprove&&!setup_request.empty()){
      const bool interact=SendMessageW(controls.at(SetupAccess),LB_GETCURSEL,0,0)==1;
      setup_workspace=broker.approve_setup(setup_request,"Xenon host "+setup_nonce,interact);
      if(setup_workspace.empty())status(ui::tr(L"Could not save approval. Check the pairing request and try again."));
    }
    if(id==SetupOpen&&!setup_workspace.empty())
      broker.open_human_tab(setup_workspace,"about:blank",status_reply(ui::tr(L"Open a non-sensitive page in the new workspace.")));
  }
  void refresh_activity(const Json& state,const std::map<std::string,std::string>& workers,
                        const std::map<std::string,std::string>& workspaces){
    std::map<std::string,Json> tabs;
    for(const auto& tab:state.at("tabs"))tabs.emplace(str(tab,"tabId"),tab);
    Json current=Json::array();
    for(const auto& row:agent_activity_rows(tabs)){
      const auto& tab=tabs.at(row.tab_id);
      auto worker=str(tab,"attentionSessionId");
      if(worker.empty())worker=str(tab,"ownerSessionId");
      const auto agent=workers.contains(worker)?workers.at(worker):ui::tr8("Agent unavailable");
      std::string line="["+utf8(activity_label(row.status))+"]  "+compact(agent,45)+"  ·  "+compact(str(tab,"workspaceDisplay"),45);
      if(!tab.value("protected",false)&&!str(tab,"title").empty())line+="  ·  "+compact(str(tab,"title"),60);
      current.push_back({{"tabId",row.tab_id},{"workspaceId",row.workspace_id},{"line",line}});
    }
    list(ActivityTabs,current,"tabId",[](const auto& row){return str(row,"line");});
    for(int id:{ActivityVisit,ActivityManage})EnableWindow(controls.at(id),!current.empty());
    SetWindowTextW(controls.at(ActivitySummary),current.empty()?ui::tr(L"No agent tabs"):ui::tr(L"Agent tabs across windows"));
    Json actions=Json::array();
    for(const auto& action:broker.recent_activity()){
      const auto worker=str(action,"agentSessionId"),ws=str(action,"workspaceId");
      const auto outcome=str(action,"state");
      const auto label=outcome=="completed"?ui::tr8("Completed"):outcome=="cancelled"?ui::tr8("Canceled"):
        outcome=="outcome_unknown"?ui::tr8("Outcome unknown"):ui::tr8("Failed");
      const auto line="#"+str(action,"sequence")+"   "+str(action,"method")+"  ·  "+label+"  ·  "+
        (workers.contains(worker)?compact(workers.at(worker),40):ui::tr8("Agent unavailable"))+"  ·  "+
        (workspaces.contains(ws)?compact(workspaces.at(ws),40):ui::tr8("Workspace"));
      actions.push_back({{"sequence",str(action,"sequence")},{"line",line}});
    }
    list(ActivityRecent,actions,"sequence",[](const auto& row){return str(row,"line");});
  }
  void refresh(){
    try {
      if(page==4)refresh_developer();
      auto s=broker.state();
      std::map<std::string,std::string> worker_names,workspace_names;
      for(const auto& worker:s["workers"])worker_names[str(worker,"agentSessionId")]=str(worker,"name");
      for(auto& workspace:s["workspaces"]){
        const auto id=str(workspace,"workspaceId");workspace_names[id]=ui::workspace_label(id,str(workspace,"displayName"),workspace.value("private",false));
      }
      for(auto& tab:s["tabs"]){auto owner=str(tab,"ownerSessionId");tab["ownerDisplay"]=owner=="human"?ui::tr8("You"):owner.empty()?ui::tr8("No owner"):worker_names.contains(owner)?worker_names[owner]:ui::tr8("Agent ")+owner.substr(0,8);if(tab.value("humanPaused",false))tab["ownerDisplay"]=tab["ownerDisplay"].get<std::string>()+ui::tr8(" (paused for you)");tab["workspaceDisplay"]=workspace_names[str(tab,"workspaceId")];}
      for(const auto& cached:engine.native_tabs())for(auto& tab:s["tabs"])if(str(tab,"tabId")==str(cached,"tabId"))tab["title"]=ui::tab_title(str(cached,"title"),str(cached,"url"));
      if(page==5)refresh_activity(s,worker_names,workspace_names);
      if(page==6)refresh_setup(s);
      list(Pairings,s["pairings"],"requestId",[](auto& j){return str(j,"name");});
      auto clients=s["clients"];
      for(auto pending:s.value("pendingRevocations",Json::array())){pending["revocationPending"]=true;clients.push_back(std::move(pending));}
      list(Clients,clients,"clientId",[](auto& j){return (j.value("revocationPending",false)?ui::tr8("NOT SAVED — retry revocation: "):"")+str(j,"name")+(j.value("connected",false)?ui::tr8(" · Connected"):ui::tr8(" · Offline"))+" · "+(j.value("policy",Json::object()).value("interaction",false)?ui::tr8("Interactive"):ui::tr8("Read-only"));});
      list(Workspaces,s["workspaces"],"workspaceId",[](auto& j){return ui::workspace_label(str(j,"workspaceId"),str(j,"displayName"),j.value("private",false));});
      for(const auto& dialog:engine.native_dialogs())for(auto& tab:s["tabs"])if(str(tab,"tabId")==str(dialog,"tabId"))tab["dialog"]=dialog;
      Json filtered=Json::array();const auto selected_workspace=str(selected(Workspaces),"workspaceId");for(const auto& tab:s["tabs"])if(str(tab,"workspaceId")==selected_workspace)filtered.push_back(tab);
      list(Tabs,filtered,"tabId",[](auto&){return std::string{};});
      Json filtered_workers=Json::array();for(auto worker:s["workers"])if(str(worker,"workspaceId")==selected_workspace){
        bool interactive=false;for(const auto& workspace:s["workspaces"])if(str(workspace,"workspaceId")==selected_workspace){const auto access=workspace["access"].value(str(worker,"clientId"),Json::object());interactive=access.value("effectivePermissions",Json::object()).value("interaction",false);}
        worker["canControl"]=interactive&&worker.value("connected",false)&&str(worker,"state")!="retiring";filtered_workers.push_back(std::move(worker));}
      list(Workers,filtered_workers,"agentSessionId",[](auto& j){return str(j,"name")+"  ·  "+str(j,"agentSessionId").substr(0,10)+(str(j,"state")=="retiring"?ui::tr8(" (retiring)"):j.value("connected",false)?"":ui::tr8(" (offline)"));});
      auto accounts=vault.list_accounts();if(accounts.value("ok",false))list(Accounts,accounts["result"]["accounts"],"accountId",[](auto& j){return str(j,"label")+"  |  "+str(j,"origin")+"  |  "+(str(j,"group")=="default"?ui::tr8("Default"):ui::tr8("Sensitive"));});
      const bool pairing=!str(selected(Pairings),"requestId").empty(),client=!str(selected(Clients),"clientId").empty(),workspace=!str(selected(Workspaces),"workspaceId").empty();
      for(int id:{Approve,Deny})EnableWindow(controls.at(id),pairing);
      for(int id:{ConfigureClient,ClientFiles,Revoke})EnableWindow(controls.at(id),client);
      for(int id:{ConfigureWorkspace,UploadGrant})EnableWindow(controls.at(id),workspace);
      EnableWindow(controls.at(Share),client&&workspace);EnableWindow(controls.at(RemoveWorkspace),workspace&&str(selected(Workspaces),"workspaceId")!="native-default");
      EnableWindow(controls.at(CloseWorkspaceTabs),workspace&&!rows[Tabs].empty());refresh_extensions();
      const auto tab=selected(Tabs);const bool has_tab=!str(tab,"tabId").empty(),dialog=tab.contains("dialog");
      EnableWindow(controls.at(Take),has_tab);EnableWindow(controls.at(Give),has_tab&&str(tab,"ownerSessionId")=="human"&&selected(Workers).value("canControl",false));
      const auto dialog_info=tab.value("dialog",Json::object());const auto dialog_message=dialog?ui::tr8(str(dialog_info,"type").c_str())+ui::tr8(" from ")+str(dialog_info,"origin")+"\r\n"+str(dialog_info,"message"):std::string(ui::tr8("No website dialog waiting."));
      if(text(DialogMessage)!=dialog_message)SetWindowTextW(controls.at(DialogMessage),wide(dialog_message).c_str());
      EnableWindow(controls.at(ResumeAuth),has_tab&&tab.value("protected",false));for(int id:{DialogAccept,DialogDismiss,DialogText})EnableWindow(controls.at(id),dialog);
      const bool account=!str(selected(Accounts),"accountId").empty();EnableWindow(controls.at(DeleteAccount),account);EnableWindow(controls.at(FillSavedAccount),has_tab);
      EnableWindow(controls.at(AccountGroupToggle),account);const auto group_action=str(selected(Accounts),"group")=="default"?ui::tr(L"Make sensitive"):ui::tr(L"Make default");
      if(text(AccountGroupToggle)!=utf8(group_action))SetWindowTextW(controls.at(AccountGroupToggle),group_action);
      EnableWindow(controls.at(ClientAccountGrant),account&&client);EnableWindow(controls.at(AccountRevoke),account&&client);EnableWindow(controls.at(Grant),account&&client&&workspace);
    }catch(const std::exception&){status(ui::tr(L"Some controls are unavailable while the vault is locked."));}
  }
  std::filesystem::path pick(bool csv){
    wchar_t path[32768]{};OPENFILENAMEW ofn{};ofn.lStructSize=sizeof(ofn);ofn.hwndOwner=window;ofn.lpstrFile=path;ofn.nMaxFile=32768;
    ofn.lpstrFilter=ui::file_filter(csv);
    ofn.Flags=OFN_FILEMUSTEXIST|OFN_PATHMUSTEXIST|OFN_NOCHANGEDIR;return GetOpenFileNameW(&ofn)?std::filesystem::path(path):std::filesystem::path{};
  }
  std::filesystem::path pick_folder(HWND owner=nullptr){
    IFileOpenDialog* dialog=nullptr;std::filesystem::path path;
    if(FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog))))return path;
    DWORD options{};dialog->GetOptions(&options);dialog->SetOptions(options|FOS_PICKFOLDERS|FOS_FORCEFILESYSTEM|FOS_PATHMUSTEXIST);
    if(SUCCEEDED(dialog->Show(owner?owner:file_window))){IShellItem* item=nullptr;if(SUCCEEDED(dialog->GetResult(&item))){PWSTR name=nullptr;if(SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH,&name))){path=name;CoTaskMemFree(name);}item->Release();}}
    dialog->Release();return path;
  }
  void refresh_files(){
    if(!file_list)return;SendMessageW(file_list,LB_RESETCONTENT,0,0);file_rows.clear();
    auto folders=files.list_folders(file_scope),singles=files.list_files(file_scope);
    if(folders.value("ok",false))for(auto entry:folders["result"]["folders"]){entry["kind"]="Folder";file_rows.push_back(std::move(entry));}
    if(singles.value("ok",false))for(auto entry:singles["result"]["files"]){entry["kind"]="File";file_rows.push_back(std::move(entry));}
    for(const auto& entry:file_rows){auto name=wide(ui::tr8(str(entry,"kind").c_str())+": "+str(entry,"name")+"  ["+str(entry,entry.contains("folderId")?"folderId":"fileId")+"]");SendMessageW(file_list,LB_ADDSTRING,0,reinterpret_cast<LPARAM>(name.c_str()));}
    if(!file_rows.empty())SendMessageW(file_list,LB_SETCURSEL,0,0);
  }
  void file_command(int id){
    try{
      if(id==1){auto path=pick(false);if(!path.empty())result(files.grant_upload(file_scope,path));}
      else if(id==2){auto path=pick_folder();if(!path.empty())result(files.grant_folder(file_scope,path));}
      else if(id==3){int n=static_cast<int>(SendMessageW(file_list,LB_GETCURSEL,0,0));if(n>=0&&static_cast<size_t>(n)<file_rows.size()){const auto& entry=file_rows[n];files.revoke_grant(file_scope,str(entry,entry.contains("folderId")?"folderId":"fileId"));status(ui::tr(L"Selected file or folder grant revoked."));}}
      else if(id==4){ShowWindow(file_window,SW_HIDE);return;}
      broker.resource_changed(file_scope.starts_with("client:")?file_scope.substr(7):"");refresh_files();
    }catch(const std::exception&){status(ui::tr(L"The file permission could not be changed."));}
  }
  static LRESULT CALLBACK file_proc(HWND h,UINT message,WPARAM wp,LPARAM lp){
    auto self=reinterpret_cast<Impl*>(GetWindowLongPtrW(h,GWLP_USERDATA));
    if(message==WM_NCCREATE){self=static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
    if(!self)return DefWindowProcW(h,message,wp,lp);
    LRESULT painted{};if(self->theme_message(h,message,wp,lp,painted))return painted;
    if(message==WM_COMMAND&&HIWORD(wp)==BN_CLICKED){self->file_command(LOWORD(wp));return 0;}
    if(message==WM_CLOSE){ShowWindow(h,SW_HIDE);return 0;}
    return DefWindowProcW(h,message,wp,lp);
  }
  void show_files(const std::string& client=""){
    auto workspace=selected(Workspaces);if(client.empty()&&workspace.value("private",false)){status(ui::tr(L"Private workspaces are human-only and do not accept agent file grants."));return;}
    file_scope=client.empty()?str(workspace,"workspaceId"):client_file_scope(client);if(file_scope.empty()){status(ui::tr(L"Select a workspace first."));return;}
    if(!file_window){
      WNDCLASSW wc{};wc.lpfnWndProc=file_proc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"XenonFilePermissions";wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);RegisterClassW(&wc);
      constexpr DWORD style=WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_THICKFRAME|WS_MAXIMIZEBOX|WS_CLIPCHILDREN;
      RECT bounds{0,0,860,420};AdjustWindowRectEx(&bounds,style,FALSE,0);
      file_window=CreateWindowExW(0,wc.lpszClassName,ui::tr(L"Xenon File Permissions"),style,CW_USEDEFAULT,CW_USEDEFAULT,bounds.right-bounds.left,bounds.bottom-bounds.top,window,nullptr,wc.hInstance,this);
      window_icon(file_window);
      auto make=[&](int id,const wchar_t* type,const wchar_t* name,int x,int y,int w,int h,DWORD style){auto child=CreateWindowExW(0,type,name,WS_CHILD|WS_VISIBLE|ui::styles(type,style),x,y,w,h,file_window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),wc.hInstance,nullptr);SendMessageW(child,WM_SETFONT,reinterpret_cast<WPARAM>(font),TRUE);ui::control_theme(child);if(std::wstring(type)==L"BUTTON")button_style(child,id==1?ButtonTone::primary:id==3?ButtonTone::caution:ButtonTone::normal);return child;};
      text_style(make(0,L"STATIC",ui::tr(L"Xenon  /  File permissions"),60,16,770,27,0),TextTone::brand,heading_font);
      text_style(make(0,L"STATIC",ui::tr(L"Approved resources remain subject to client and workspace permissions."),26,82,808,24,0),TextTone::muted);
      file_list=make(10,L"LISTBOX",L"",26,114,808,230,WS_BORDER|WS_VSCROLL|WS_HSCROLL|WS_TABSTOP);
      make(1,L"BUTTON",ui::tr(L"Grant file"),26,376,150,30,WS_TABSTOP);make(2,L"BUTTON",ui::tr(L"Grant folder"),188,376,150,30,WS_TABSTOP);
      make(3,L"BUTTON",ui::tr(L"Revoke selected"),350,376,170,30,WS_TABSTOP);make(4,L"BUTTON",ui::tr(L"Close"),684,376,150,30,WS_TABSTOP);
    }
    if(!prompt_layouts.contains(file_window))remember_prompt(file_window);
    SetWindowTextW(file_window,wide(ui::tr8("Xenon File Permissions — ")+file_scope).c_str());refresh_files();ShowWindow(file_window,SW_SHOWNORMAL);SetForegroundWindow(file_window);
  }
  void poll_removal_results(){
    std::deque<Json> results;{std::lock_guard lock(removal_results->mutex);results.swap(removal_results->values);}
    for(const auto& value:results){
      if(value.value("ok",false)){
        const auto detail=value.value("result",Json::object());
        status(detail.value("profileCleanup",std::string{})=="memory_only"?
          ui::tr(L"Private workspace removed. Saved passwords and downloaded files were kept."):
          ui::tr(L"Workspace removed. Its site data will be deleted on the next launch; locked files are retried later. Saved passwords and downloaded files were kept."));
      }else result(value);
    }
    if(!results.empty())refresh();
  }
  void remove_selected_workspace(){
    const auto workspace=selected(Workspaces);const auto id=str(workspace,"workspaceId");
    if(id.empty()){status(ui::tr(L"Select the workspace to remove."));return;}
    if(id=="native-default"){status(ui::tr(L"Personal is the default workspace and cannot be removed. Other workspaces can be removed here."));return;}
    if(workspace.value("removing",false)&&str(workspace,"removalStatus")!="retry"){
      status(ui::tr(L"Workspace removal is already in progress. Finish any held input or answer its pending website dialog."));return;
    }
    const auto name=str(workspace,"displayName");
    const auto message=wide(ui::tr8("Remove ")+name+ui::tr8("?\n\nThis closes all its tabs, stops its agents and downloads, and removes its agent and file permissions. Unsaved work in those tabs will be lost.\n\n")+
      std::string(workspace.value("private",false)?ui::tr8("Its private browsing session will be discarded."):ui::tr8("Its cookies, sign-in sessions, history and other profile data will be deleted on the next launch. Files that are still locked will be retried on later launches."))+
      ui::tr8("\n\nSaved passwords in the shared vault, downloaded files and files from approved folders will be kept. Tabs and stored data in other workspaces are kept."));
    if(MessageBoxW(window,message.c_str(),ui::tr(L"Remove workspace"),MB_YESNO|MB_ICONWARNING|MB_DEFBUTTON2)!=IDYES)return;
    if(file_window&&file_scope==id){DestroyWindow(file_window);file_window=nullptr;file_list=nullptr;file_rows.clear();file_scope.clear();}
    const auto notices=removal_results;const auto target=window;
    status(ui::tr(L"Removing workspace. Waiting for active input to finish before closing its tabs…"));
    broker.remove_workspace(id,[notices,target](Json value){
      {std::lock_guard lock(notices->mutex);notices->values.push_back(std::move(value));}
      PostMessageW(target,RemovalNotice,0,0);
    });
  }
  // Thread-safe status for replies from the broker's I/O worker or CEF.
  Reply status_reply(std::wstring success_text){
    auto queue=status_queue;const auto target=window;
    return [queue,target,success_text=std::move(success_text)](Json value){
      const auto message=value.value("ok",false)?success_text:ui::error_text(str(value.value("error",Json::object()),"message"));
      {std::lock_guard lock(queue->mutex);queue->values.push_back(message);}PostMessageW(target,StatusNotice,0,0);
    };
  }
  void poll_status(){std::deque<std::wstring> values;{std::lock_guard lock(status_queue->mutex);values.swap(status_queue->values);}if(!values.empty()){status(values.back());refresh();}}
  Json selected_extension(){const int n=ListView_GetNextItem(controls.at(ExtensionList),-1,LVNI_SELECTED);return n>=0&&static_cast<size_t>(n)<extension_rows.size()?extension_rows[static_cast<size_t>(n)]:Json::object();}
  void close_extension_install(){
    if(extension_download)extension_download->cancel=true;
    extension_package.reset();if(extension_window)DestroyWindow(extension_window);
    extension_window=nullptr;extension_link=nullptr;extension_review=nullptr;extension_action=nullptr;extension_confirm=nullptr;extension_message=nullptr;
  }
  void poll_extension_install(){
    if(!extension_download)return;
    std::optional<web_store::Package> package;std::string error;
    {std::lock_guard lock(extension_download->mutex);if(!extension_download->done)return;
      if(!extension_download->cancel){package=std::move(extension_download->package);error=std::move(extension_download->error);}}
    if(extension_worker.joinable())extension_worker.join();extension_download.reset();
    if(!extension_window)return;
    EnableWindow(extension_action,TRUE);
    if(!package){EnableWindow(extension_link,TRUE);SetWindowTextW(extension_message,wide(error).c_str());return;}
    extension_package=std::move(package);
    auto review=wide(extension_package->permission_review());
    // EDIT scrolls the complete review; neither scopes nor the manifest are truncated.
    for(size_t at=0;(at=review.find(L'\n',at))!=std::wstring::npos;++at)if(!at||review[at-1]!=L'\r'){review.insert(at,L"\r");++at;}
    SetWindowTextW(extension_review,review.c_str());ShowWindow(extension_review,SW_SHOW);
    ShowWindow(extension_action,SW_HIDE);ShowWindow(extension_confirm,SW_SHOW);
    SetWindowTextW(extension_message,ui::tr(L"Package verified. Review the permissions and site access below before installing."));
    SetFocus(GetDlgItem(extension_window,IDCANCEL)); // Installation is never the default keyboard action.
  }
  void extension_install_action(bool confirm=false){
    if(vault.locked()){close_extension_install();return;}
    if(extension_package&&confirm){
      try{const auto record=extensions.install_web_store(*extension_package);close_extension_install();refresh_extensions();status(ui::format(ui::tr(L"{0} added. Restart Xenon to load it."),{wide(record.name)}));}
      catch(const std::exception& error){SetWindowTextW(extension_message,ui::error_text(error.what()).c_str());}
      return;
    }
    if(extension_package||confirm)return;
    if(extension_download)return;
    try{
      auto link=ui::text(extension_link);const auto begin=link.find_first_not_of(" \t\r\n"),end=link.find_last_not_of(" \t\r\n");link=begin==std::string::npos?"":link.substr(begin,end-begin+1);
      const auto id=web_store::extension_id(link);if(extensions.find(id))throw std::runtime_error("This extension is already installed. Remove it before adding it again.");
      if(extensions.list().size()>=ExtensionStore::max_extensions)throw std::runtime_error("Remove an extension before adding another.");
      auto state=std::make_shared<ExtensionDownload>();extension_download=state;
      try{extension_worker=std::thread([state,id]{
        try{auto package=web_store::unpack(web_store::download(id,state->cancel),state->cancel);std::lock_guard lock(state->mutex);if(!state->cancel)state->package=std::move(package);}
        catch(const std::runtime_error& error){std::lock_guard lock(state->mutex);state->error=error.what();}
        catch(...){std::lock_guard lock(state->mutex);state->error="The extension package could not be processed.";}
        std::lock_guard lock(state->mutex);state->done=true;
      });}catch(...){extension_download.reset();throw;}
      EnableWindow(extension_link,FALSE);EnableWindow(extension_action,FALSE);
      SetWindowTextW(extension_message,ui::tr(L"Downloading and verifying the extension… Cancel to discard it."));
    }catch(const std::exception& error){SetWindowTextW(extension_message,ui::error_text(error.what()).c_str());}
  }
  static LRESULT CALLBACK extension_install_proc(HWND h,UINT msg,WPARAM wp,LPARAM lp){
    try{
      auto self=reinterpret_cast<Impl*>(GetWindowLongPtrW(h,GWLP_USERDATA));
      if(msg==WM_NCCREATE){self=static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
      if(!self)return DefWindowProcW(h,msg,wp,lp);
      LRESULT painted{};if(self->theme_message(h,msg,wp,lp,painted))return painted;
      if(msg==WM_COMMAND&&HIWORD(wp)==BN_CLICKED){if(LOWORD(wp)==IDCANCEL)self->close_extension_install();else if(LOWORD(wp)==10||LOWORD(wp)==13)self->extension_install_action(LOWORD(wp)==13);return 0;}
      if(msg==WM_CLOSE){self->close_extension_install();return 0;}
      if(msg==WM_DESTROY){self->extension_window=nullptr;self->extension_package.reset();if(self->extension_download)self->extension_download->cancel=true;return 0;}
      return DefWindowProcW(h,msg,wp,lp);
    }catch(...){return msg==WM_NCCREATE?FALSE:0;}
  }
  void show_extension_install(){
    if(vault.locked())return;
    if(extension_window){ShowWindow(extension_window,SW_SHOWNORMAL);SetForegroundWindow(extension_window);return;}
    poll_extension_install();if(extension_download){status(ui::tr(L"Canceling the previous extension download. Try again shortly."));return;}
    WNDCLASSW wc{};wc.lpfnWndProc=extension_install_proc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"XenonWebStoreInstall";wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);RegisterClassW(&wc);
    const auto d=[&](int value){return ui::dip(window,value);};RECT owner{};GetWindowRect(window,&owner);
    extension_window=CreateWindowExW(WS_EX_CONTROLPARENT,wc.lpszClassName,ui::tr(L"Install from Chrome Web Store link"),WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_THICKFRAME|WS_CLIPCHILDREN,owner.left+d(80),owner.top+d(30),d(850),d(700),window,nullptr,wc.hInstance,this);
    if(!extension_window)return;window_icon(extension_window);
    auto add=[&](int id,const wchar_t* type,const wchar_t* title,int x,int y,int w,int height,DWORD extra=0){auto control=CreateWindowExW(0,type,title,WS_CHILD|WS_VISIBLE|ui::styles(type,extra),d(x),d(y),d(w),d(height),extension_window,reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),wc.hInstance,nullptr);if(std::wstring(type)==L"BUTTON")button_style(control);return control;};
    add(0,L"STATIC",ui::tr(L"Paste the extension's HTTPS link from chromewebstore.google.com."),20,18,790,32);
    extension_link=add(11,L"EDIT",L"",20,54,790,30,WS_BORDER|WS_TABSTOP|ES_AUTOHSCROLL);SendMessageW(extension_link,EM_SETLIMITTEXT,4096,0);
    extension_message=add(0,L"STATIC",ui::tr(L"Xenon will download and verify the package, then ask you to review its permissions."),20,96,790,48);
    extension_review=add(12,L"EDIT",L"",20,156,790,410,WS_BORDER|WS_TABSTOP|WS_VSCROLL|ES_READONLY|ES_MULTILINE|ES_AUTOVSCROLL);
    SendMessageW(extension_review,EM_SETLIMITTEXT,16*1024*1024,0);ShowWindow(extension_review,SW_HIDE);
    extension_action=add(10,L"BUTTON",ui::tr(L"Download and review"),20,588,250,34,WS_TABSTOP);
    // A separate command and position prevent a queued second download click
    // from becoming an installation after the asynchronous review completes.
    extension_confirm=add(13,L"BUTTON",ui::tr(L"Install extension"),354,588,250,34,WS_TABSTOP);ShowWindow(extension_confirm,SW_HIDE);
    add(IDCANCEL,L"BUTTON",ui::tr(L"Cancel"),650,588,160,34,WS_TABSTOP);
    remember_prompt(extension_window);ShowWindow(extension_window,SW_SHOWNORMAL);SetForegroundWindow(extension_window);SetFocus(extension_link);
  }
  void refresh_extensions(){
    std::vector<Json> next;for(const auto& record:extensions.list()){auto row=record.json();row["active"]=extensions.active(record.id);next.push_back(std::move(row));}
    if(next==extension_rows){extension_buttons();return;}
    const auto previous=str(selected_extension(),"id");auto list=controls.at(ExtensionList);ListView_DeleteAllItems(list);extension_rows=std::move(next);int match=-1;
    for(size_t n=0;n<extension_rows.size();++n){const auto& row=extension_rows[n];auto name=wide(str(row,"name"));LVITEMW item{};item.mask=LVIF_TEXT;item.iItem=static_cast<int>(n);item.pszText=name.data();ListView_InsertItem(list,&item);
      auto version=wide(str(row,"version"));ListView_SetItemText(list,static_cast<int>(n),1,version.data());
      const bool enabled=row.value("enabled",false),active=row.value("active",false);
      std::wstring state=enabled?(active?ui::tr(L"On"):ui::tr(L"On after restart")):(active?ui::tr(L"Off after restart"):ui::tr(L"Off"));ListView_SetItemText(list,static_cast<int>(n),2,state.data());
      auto id=wide(str(row,"id"));ListView_SetItemText(list,static_cast<int>(n),3,id.data());if(str(row,"id")==previous)match=static_cast<int>(n);}
    if(match<0&&!extension_rows.empty())match=0;if(match>=0)ListView_SetItemState(list,match,LVIS_SELECTED|LVIS_FOCUSED,LVIS_SELECTED|LVIS_FOCUSED);
    extension_buttons();
  }
  void extension_buttons(){
    const auto row=selected_extension();const bool chosen=!str(row,"id").empty(),active=row.value("active",false)&&row.value("enabled",false);
    for(int id:{static_cast<int>(ExtensionToggle),static_cast<int>(ExtensionRemove)})EnableWindow(controls.at(id),chosen);
    EnableWindow(controls.at(ExtensionOptions),active&&!str(row,"optionsPage").empty());EnableWindow(controls.at(ExtensionPopup),active&&!str(row,"popupPage").empty());
    const auto caption=row.value("enabled",true)?ui::tr(L"Disable"):ui::tr(L"Enable");if(ui::text(controls.at(ExtensionToggle))!=ui::utf8(caption))SetWindowTextW(controls.at(ExtensionToggle),caption);
  }
  // Opens an active extension's own page in a new human-owned tab. Agents
  // cannot read or operate non-web pages; private workspaces load none.
  void open_extension_page(const std::string& id,const std::string& page){
    auto workspace=str(selected(Workspaces),"workspaceId");if(workspace.empty()||selected(Workspaces).value("private",false))workspace="native-default";
    const auto url="chrome-extension://"+id+"/"+page;auto& owner=engine;const auto report=status_reply(ui::tr(L"Extension page opened in a new tab."));
    broker.open_human_tab(workspace,"about:blank",[&owner,url,report](Json value){
      if(!value.value("ok",false)){report(std::move(value));return;}
      owner.native_command(str(value.value("result",Json::object()),"tabId"),"extension-page",url,report);
    });
  }
  void extension_command(int id){
    try{
      if(id==ExtensionLoad){
        const auto folder=pick_folder(window);if(folder.empty())return;
        const auto record=extensions.install_unpacked(folder);
        status(ui::format(ui::tr(L"{0} added. Restart Xenon to load it."),{wide(record.name)}));
      }else{
        const auto row=selected_extension();const auto extension=str(row,"id");if(extension.empty()){status(ui::tr(L"Select an extension first."));return;}
        if(id==ExtensionToggle){const bool enable=!row.value("enabled",true);
          status(extensions.set_enabled(extension,enable)?(enable?ui::tr(L"Extension turned on. Restart Xenon to load it."):ui::tr(L"Extension turned off. Restart Xenon to stop it completely.")):ui::tr(L"The extension setting could not be saved."));}
        else if(id==ExtensionRemove){
          if(MessageBoxW(window,ui::format(ui::tr(L"Remove {0} from Xenon?\n\nIts files are deleted now, or when Xenon next starts if it is running. Data it saved inside websites' workspaces may remain."),{wide(str(row,"name"))}).c_str(),ui::tr(L"Remove extension"),MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2)!=IDYES)return;
          status(extensions.remove(extension)?ui::tr(L"Extension removed."):ui::tr(L"The extension could not be removed."));}
        else if(id==ExtensionOptions||id==ExtensionPopup)open_extension_page(extension,str(row,id==ExtensionOptions?"optionsPage":"popupPage"));
      }
      engine.set_extension_ids(extensions.active_ids());refresh_extensions();
    }catch(const std::runtime_error& error){status(ui::error_text(error.what()));}
  }
  void show_section(int target,const std::string& select){
    if(target==3&&select!="legacy"){engine.open_extensions_manager("native-default","chrome://extensions/",status_reply(ui::tr(L"Extension manager opened.")));return;}
    page=std::clamp(target,0,6);layout_main();refresh();
    if(page==1&&!select.empty())for(size_t n=0;n<rows[Workspaces].size();++n)if(str(rows[Workspaces][n],"workspaceId")==select){SendMessageW(controls.at(Workspaces),LB_SETCURSEL,n,0);refresh();break;}
    if(page==2&&!select.empty())for(size_t n=0;n<rows[Accounts].size();++n)if(str(rows[Accounts][n],"origin")==select){SendMessageW(controls.at(Accounts),LB_SETCURSEL,n,0);refresh();break;}
    apply_theme();ShowWindow(window,SW_SHOWNORMAL);SetForegroundWindow(window);
  }
  void command(int id){
    try {
      if(button_page(id)>=0){if(button_page(id)==3){show_section(3,{});return;}page=button_page(id);layout_main();}
      else if(id==ActivityVisit&&open_agent_tab)open_agent_tab(str(selected(ActivityTabs),"tabId"));
      else if(id==ActivityManage){show_section(1,str(selected(ActivityTabs),"workspaceId"));return;}
      else if(id>=SetupCopy&&id<=SetupOpen)setup_action(id);
      else if(id==DeveloperToggle){broker.set_developer_mode(!broker.developer_trace().value("enabled",false));refresh_developer();}
      else if(id==DeveloperClear){broker.clear_developer_trace();refresh_developer();}
      else if(id==UncertainClickToggle){engine.set_uncertain_click_collection(!engine.uncertain_click_log_status().value("enabled",false));refresh_developer();const auto log=engine.uncertain_click_log_status();status(log.value("error",std::string{}).empty()?ui::tr(L"Local agent-click diagnostics only. No URLs, text, values or images. Collection is off after restart."):wide(log.value("error",std::string{})));}
      else if(id==UncertainClickClear){engine.clear_uncertain_click_log();refresh_developer();const auto log=engine.uncertain_click_log_status();status(log.value("error",std::string{}).empty()?ui::tr(L"Local click log cleared."):wide(log.value("error",std::string{})));}
      else if(id==UncertainClickFolder){const auto log=engine.uncertain_click_log_status();const auto directory=wide(log.value("directory",std::string{}));if(GetFileAttributesW(directory.c_str())!=INVALID_FILE_ATTRIBUTES)ShellExecuteW(window,L"open",directory.c_str(),nullptr,nullptr,SW_SHOWNORMAL);else status(ui::tr(L"Enable collection to create the local log folder."));}
      else if(id==ConfigureClient)show_configuration(false);
      else if(id==ConfigureWorkspace)show_configuration(true);
      else if(id==ClientFiles)show_files(str(selected(Clients),"clientId"));
      else if(id==Approve){if(broker.approve_pairing(str(selected(Pairings),"requestId")))status(ui::tr(L"Client paired with read-only permissions. Configure it and share a workspace to allow access."));}
      else if(id==Deny)broker.deny_pairing(str(selected(Pairings),"requestId"));
      else if(id==Revoke){
        const auto revoked=broker.revoke_client(str(selected(Clients),"clientId"));
        if(revoked==Broker::RevocationStatus::durable){files.revoke_scope(client_file_scope(str(selected(Clients),"clientId")));status(ui::tr(L"Client access revoked and saved. Its queued actions were canceled."));}
        else if(revoked==Broker::RevocationStatus::pending)status(ui::tr(L"Client blocked for this run, but revocation could not be saved. Restarting can restore access. Select its NOT SAVED row and click Revoke / retry."));
        else status(ui::tr(L"Select a paired client or an unsaved revocation to retry."));
      }
      else if(id==Share){status(broker.share_workspace(str(selected(Workspaces),"workspaceId"),str(selected(Clients),"clientId"))?ui::tr(L"Workspace shared with the selected client."):ui::tr(L"Select a client and workspace."));}
      else if(id==Take){broker.human_acquire(str(selected(Tabs),"tabId"));status(ui::tr(L"Ownership requested for you until explicitly given to an agent. Current input will finish."));}
      else if(id==Give){broker.human_release(str(selected(Tabs),"tabId"),str(selected(Workers),"agentSessionId"));status(ui::tr(L"Control offered to the selected connected agent in this workspace."));}
      else if(id==Stop){broker.stop_all();status(ui::tr(L"All agent control stopped. Restart Xenon to accept clients again."));}
      else if(id==ResumeAuth){
        if(MessageBoxW(window,ui::tr(L"Resume agent observations for this tab? Confirm that login is finished and no password, code, recovery key, or other secret is visible."),ui::tr(L"Resume observations"),MB_YESNO|MB_ICONQUESTION)==IDYES){engine.release_protection(str(selected(Tabs),"tabId"));status(ui::tr(L"Protected authentication ended for the selected tab."));}
      }
      else if(id==DialogAccept||id==DialogDismiss){engine.answer_native_dialog(str(selected(Tabs),"tabId"),id==DialogAccept,text(DialogText));SetWindowTextW(controls[DialogText],L"");status(ui::tr(L"Selected tab's script dialog answered."));}
      else if(id==FillSavedAccount)request_autofill();
      else if(id==Save){
        const auto group=SendMessageW(controls.at(SaveSensitive),BM_GETCHECK,0,0)==BST_CHECKED?AccountGroup::sensitive:AccountGroup::default_group;
        auto user=text(Username),pass=text(Password);result(vault.save(text(Origin),user,pass,text(Label),{},group));SecureZeroMemory(user.data(),user.size());SecureZeroMemory(pass.data(),pass.size());SetWindowTextW(controls[Password],L"");SetWindowTextW(controls[Username],L"");
      }
      else if(id==Import){
        auto path=pick(true);
        if(!path.empty()){
          files.deny_source(path);
          auto preview=vault.preview_csv(path);
          if(!preview.value("ok",false)){result(preview);return;}
          const auto& data=preview.at("result");
          std::wstring details=ui::tr(L"Review this local password import. Usernames and passwords are masked.\n\nValid rows: ")+std::to_wstring(data.at("validRows").get<size_t>())+
            ui::tr(L"\nInvalid rows to skip: ")+std::to_wstring(data.at("invalidRows").get<size_t>())+
            ui::tr(L"\nDuplicate/existing rows: ")+std::to_wstring(data.at("duplicates").get<size_t>())+
            ui::tr(L"\nConflicting rows: ")+std::to_wstring(data.at("conflicts").get<size_t>())+L"\n\n";
          size_t shown=0;
          for(const auto& item:data.at("preview")){
            if(shown++==12){details+=ui::tr(L"Additional accounts are included in the counts above.\n");break;}
            details+=wide(str(item,"origin"))+L" | "+wide(str(item,"usernameLabel"))+L" | "+wide(ui::tr8(str(item,"status").c_str()))+L"\n";
          }
          if(data.at("validRows").get<size_t>()==0){status(ui::tr(L"The CSV contains no supported HTTPS logins. Nothing was imported."));return;}
          details+=ui::tr(L"\nImport these logins? The source CSV remains unencrypted on disk until you remove it.");
          if(MessageBoxW(window,details.c_str(),ui::tr(L"Preview password import"),MB_YESNO|MB_ICONQUESTION|MB_DEFBUTTON2)!=IDYES){status(ui::tr(L"Import canceled. Nothing was imported."));return;}
          const auto group_answer=MessageBoxW(window,ui::tr(L"Which group should newly imported accounts join?\n\nYes: Default. Clients and workspaces that allow Default passwords can use them.\nNo: Sensitive. Each account needs its own grant.\nCancel: import nothing.\n\nAccounts that already exist keep their group."),ui::tr(L"Choose password group"),MB_YESNOCANCEL|MB_ICONQUESTION|MB_DEFBUTTON2);
          if(group_answer==IDCANCEL){status(ui::tr(L"Import canceled. Nothing was imported."));return;}
          const auto group=group_answer==IDYES?AccountGroup::default_group:AccountGroup::sensitive;
          bool replace=false;
          if(data.at("conflicts").get<size_t>()>0){
            const auto answer=MessageBoxW(window,ui::tr(L"Some accounts have different passwords in the CSV.\n\nYes: replace conflicting saved passwords with the CSV values.\nNo: keep existing passwords and skip conflicting rows.\nCancel: import nothing."),ui::tr(L"Resolve password conflicts"),MB_YESNOCANCEL|MB_ICONQUESTION|MB_DEFBUTTON2);
            if(answer==IDCANCEL){status(ui::tr(L"Import canceled. Nothing was imported."));return;}
            replace=answer==IDYES;
          }
          auto imported=vault.import_csv(path,replace,str(data,"fileDigest"),group);result(imported);
          if(imported.value("ok",false)){
            const auto& counts=imported.at("result");
            status(ui::tr(L"Imported ")+std::to_wstring(counts.at("created").get<size_t>())+ui::tr(L", updated ")+std::to_wstring(counts.at("updated").get<size_t>())+
              ui::tr(L", skipped conflicts ")+std::to_wstring(counts.at("conflicts").get<size_t>())+ui::tr(L". Remove the source CSV when finished."));
          }
        }
      }
      else if(id==ClientAccountGrant){auto a=selected(Accounts);status(broker.grant_client_account(str(selected(Clients),"clientId"),str(a,"accountId"),str(a,"origin"))?ui::tr(L"Account granted to this client for its exact HTTPS origin."):ui::tr(L"Select a client and saved account."));}
      else if(id==AccountRevoke){auto a=selected(Accounts);status(broker.revoke_account(str(selected(Clients),"clientId"),"",str(a,"accountId"))?ui::tr(L"Client account permission revoked."):ui::tr(L"Account access blocked; the change could not be saved."));}
      else if(id==AccountGroupToggle){auto account=selected(Accounts);if(!account.empty()){const bool to_default=str(account,"group")!="default";
        auto changed=vault.set_group(str(account,"accountId"),to_default?AccountGroup::default_group:AccountGroup::sensitive);
        if(!changed.value("ok",false))result(changed);
        else{if(!to_default)broker.resource_changed("");status(to_default?ui::tr(L"Account moved to Default. Clients and workspaces that allow Default passwords can use it."):ui::tr(L"Account moved to Sensitive. Only its individual grants still apply."));}}}
      else if(id==DeleteAccount){auto account=selected(Accounts);if(!account.empty()&&MessageBoxW(window,ui::tr(L"Remove this saved account from Xenon?"),ui::tr(L"Remove account"),MB_YESNO|MB_ICONQUESTION)==IDYES){result(vault.remove(str(account,"accountId")));broker.resource_changed("");}}
      else if(id==Grant){auto a=selected(Accounts);status(broker.grant_account(str(selected(Clients),"clientId"),str(selected(Workspaces),"workspaceId"),str(a,"accountId"),str(a,"origin"))?ui::tr(L"Selected account allowed for this client, workspace, and exact origin."):ui::tr(L"Select an account, a paired client, and a shared workspace."));}
      else if(id==NewWorkspace){show_configuration(true,true);}
      else if(id==RemoveWorkspace)remove_selected_workspace();
      else if(id==CloseWorkspaceTabs){const auto chosen=selected(Workspaces);const auto workspace=str(chosen,"workspaceId");
        if(!workspace.empty()&&ui::confirm_close_tabs(window,rows[Tabs].size(),ui::workspace_label(workspace,str(chosen,"displayName"),chosen.value("private",false)))){
          status(ui::tr(L"Closing the workspace's tabs after active agent input finishes…"));broker.close_workspace_tabs(workspace,status_reply(ui::tr(L"Workspace tabs closed. The workspace and its data were kept.")));}}
      else if(id==ExtensionWebStore)show_extension_install();
      else if(id>=ExtensionLoad&&id<=ExtensionPopup)extension_command(id);
      else if(id==PrivateWorkspace){broker.open_human_workspace("about:blank",[this](Json r){result(r);},true);}
      else if(id==RestoreSession){
        auto state=broker.state();std::vector<std::string> allowed;for(const auto& workspace:state["workspaces"])if(!workspace.value("private",false))allowed.push_back(str(workspace,"workspaceId"));
        engine.restore_session(allowed,[this](Json r){if(r.value("ok",false))status(ui::tr(L"Restored ")+std::to_wstring(r["result"].value("restored",0))+ui::tr(L" tabs with human control. Closed, private and protected tabs are excluded."));else result(r);});
      }
      else if(id==UploadGrant)show_files();
      else if(id==CheckUpdates)show_updates();
      refresh();
    }catch(const std::exception&){status(ui::tr(L"The operation failed. No secret details were logged."));}
  }
  void layout_main(){if(!font)return;const auto panel=content_bounds();auto d=[&](int value){return ui::dip(window,value);};const int left=panel.left+d(24),body_top=d(100),width=panel.right-left-d(24),height=panel.bottom-d(16)-body_top;
    for(const auto& entry:placements){const auto r=entry.bounds;const int id=GetDlgCtrlID(entry.control);if(id==Brand)MoveWindow(entry.control,d(24),d(30),d(168),d(34),TRUE);
      else if(id==SectionTitle)MoveWindow(entry.control,left,d(36),std::max(100,width-d(220)),d(36),TRUE);
      else if(id==CheckUpdates)MoveWindow(entry.control,panel.right-d(190),d(38),d(166),d(30),TRUE);
      else if(button_page(id)>=0)MoveWindow(entry.control,d(20),d(102+button_page(id)*52),d(176),d(40),TRUE);
      else MoveWindow(entry.control,left+MulDiv(r.left-24,width,912),body_top+MulDiv(r.top-116,height,553),MulDiv(r.right-r.left,width,912),MulDiv(r.bottom-r.top,height,553),TRUE);
      ShowWindow(entry.control,entry.page<0||entry.page==page?SW_SHOW:SW_HIDE);if(button_page(id)>=0)InvalidateRect(entry.control,nullptr,TRUE);}
    SetWindowTextW(controls.at(SectionTitle),page==0?ui::tr(L"Clients"):page==1?ui::tr(L"Workspaces"):page==2?ui::tr(L"Passwords"):page==3?ui::tr(L"Extensions"):page==5?ui::tr(L"Agent activity"):page==6?ui::tr(L"Connect an agent"):ui::tr(L"Developer mode"));InvalidateRect(window,nullptr,TRUE);}
  void apply_theme(){ui::icons(window);for(const auto& entry:placements)ui::control_theme(entry.control);const auto colors=ui::palette();applied_palette=colors;for(int id:{static_cast<int>(Tabs),static_cast<int>(ExtensionList)}){auto table=controls.at(id);ListView_SetBkColor(table,colors.canvas);ListView_SetTextBkColor(table,colors.canvas);ListView_SetTextColor(table,colors.ink);}InvalidateRect(window,nullptr,TRUE);
    for(const auto& [prompt,layout]:prompt_layouts){ui::icons(prompt);for(const auto& [child,bounds]:layout.children)ui::control_theme(child);InvalidateRect(prompt,nullptr,TRUE);}
    for(auto& config:configurations)if(config->window){ui::icons(config->window);ListView_SetBkColor(config->resources,colors.canvas);ListView_SetTextBkColor(config->resources,colors.canvas);ListView_SetTextColor(config->resources,colors.ink);InvalidateRect(config->window,nullptr,TRUE);}}
  void build(){
    font=ui::font(window);heading_font=ui::font(window,16,FW_SEMIBOLD);brand_font=ui::font(window,24,FW_SEMIBOLD);small_font=ui::font(window,13);window_icon(window);building_page=-1;
    text_style(add(Brand,L"STATIC",L"Xenon",24,17,168,34),TextTone::normal,brand_font);text_style(add(SectionTitle,L"STATIC",ui::tr(L"Clients"),232,36,500,36),TextTone::normal,brand_font);button(CheckUpdates,ui::tr(L"Check for updates"),770,20,166);
    button(PageClients,ui::tr(L"Clients"),24,68,150);button(PageWorkspaces,ui::tr(L"Workspaces"),186,68,150);button(PagePasswords,ui::tr(L"Passwords"),348,68,150);button(PageExtensions,ui::tr(L"Extensions"),510,68,150);
    button(PageDeveloper,ui::tr(L"Developer mode"),672,68,150);
    button(PageActivity,ui::tr(L"Agent activity"),24,68,150);
    button(PageSetup,ui::tr(L"Connect an agent"),24,68,150);
    for(int id:{PageClients,PageWorkspaces,PagePasswords,PageExtensions,PageDeveloper,PageActivity,PageSetup})SetPropW(controls.at(id),L"XenonConnected",reinterpret_cast<HANDLE>(1));
    building_page=0;
    label(ui::tr(L"Pairing requests"),24,118,500,TextTone::heading);label(ui::tr(L"Approve only clients you recognize."),24,146,870,TextTone::muted);
    add(Pairings,L"LISTBOX",L"",24,177,912,110,WS_BORDER|WS_VSCROLL|LBS_NOTIFY|WS_TABSTOP);button(Approve,ui::tr(L"Approve"),24,301);button(Deny,ui::tr(L"Deny"),161,301);
    label(ui::tr(L"Paired clients · connection and access"),24,350,900,TextTone::heading);add(Clients,L"LISTBOX",L"",24,381,912,160,WS_BORDER|WS_VSCROLL|LBS_NOTIFY|WS_TABSTOP);
    button(ConfigureClient,ui::tr(L"Configure"),24,557,130);button(ClientFiles,ui::tr(L"File resources"),166,557,150);button(Revoke,ui::tr(L"Revoke / retry"),328,557,150);button(Stop,ui::tr(L"Stop all agents"),786,557,150);
    building_page=1;
    label(ui::tr(L"Workspaces"),24,116,425,TextTone::heading);label(ui::tr(L"Connected agents in selected workspace"),490,116,440,TextTone::heading);
    add(Workspaces,L"LISTBOX",L"",24,145,445,110,WS_BORDER|WS_VSCROLL|LBS_NOTIFY|WS_TABSTOP);add(Workers,L"LISTBOX",L"",490,145,446,110,WS_BORDER|WS_VSCROLL|LBS_NOTIFY|WS_TABSTOP);
    button(NewWorkspace,ui::tr(L"Create workspace"),24,267,155);button(ConfigureWorkspace,ui::tr(L"Configure"),187,267,110);button(RemoveWorkspace,ui::tr(L"Remove"),305,267,85);button(PrivateWorkspace,ui::tr(L"Private workspace"),398,267,142);button(RestoreSession,ui::tr(L"Restore last session"),548,267,164);button(UploadGrant,ui::tr(L"Files"),720,267,70);button(Share,ui::tr(L"Share read-only"),798,267,138);
    label(ui::tr(L"Tabs in selected workspace"),24,317,700,TextTone::heading);button(CloseWorkspaceTabs,ui::tr(L"Close all tabs…"),756,311,180,ButtonTone::caution);add(Tabs,WC_LISTVIEWW,L"",24,346,912,110,WS_BORDER|LVS_REPORT|LVS_SINGLESEL|WS_TABSTOP);auto table=controls.at(Tabs);ListView_SetExtendedListViewStyle(table,LVS_EX_FULLROWSELECT|LVS_EX_DOUBLEBUFFER);int column=0;for(const auto& [title,width]:std::vector<std::pair<const wchar_t*,int>>{{ui::tr(L"Title"),330},{ui::tr(L"Agent"),165},{ui::tr(L"Status"),175},{ui::tr(L"Tab ID"),225}}){LVCOLUMNW value{};value.mask=LVCF_TEXT|LVCF_WIDTH;value.cx=ui::dip(window,width);value.pszText=const_cast<LPWSTR>(title);ListView_InsertColumn(table,column++,&value);}
    add(DialogMessage,L"EDIT",ui::tr(L"No website dialog waiting."),24,466,912,67,WS_BORDER|ES_MULTILINE|ES_READONLY|WS_VSCROLL|WS_TABSTOP);
    button(Take,ui::tr(L"Take ownership"),24,545,145);button(Give,ui::tr(L"Give to agent"),181,545,140);button(ResumeAuth,ui::tr(L"Resume after login"),333,545,175);button(DialogAccept,ui::tr(L"Accept dialog"),520,545,135);button(DialogDismiss,ui::tr(L"Dismiss"),667,545,100);add(DialogText,L"EDIT",L"",779,545,157,28,WS_BORDER|WS_TABSTOP|ES_AUTOHSCROLL);
    building_page=2;
    label(ui::tr(L"Saved accounts · shared encrypted vault"),24,116,870,TextTone::heading);add(Accounts,L"LISTBOX",L"",24,149,912,148,WS_BORDER|WS_VSCROLL|LBS_NOTIFY|WS_TABSTOP);
    button(Import,ui::tr(L"Import CSV"),24,309,135);button(DeleteAccount,ui::tr(L"Remove account"),171,309,160);button(FillSavedAccount,ui::tr(L"Fill selected login tab"),343,309,210);button(AccountGroupToggle,ui::tr(L"Make sensitive"),565,309,170);
    text_style(add(0,L"STATIC",ui::tr(L"Default accounts reach every client and workspace that allows Default passwords. Grant Sensitive accounts individually with the client and workspace selected in the other sections. Grants use exact HTTPS origins."),24,345,912,38),TextTone::muted,small_font);button(ClientAccountGrant,ui::tr(L"Grant to client"),24,388,190);button(AccountRevoke,ui::tr(L"Revoke client grant"),226,388,190);button(Grant,ui::tr(L"Grant in workspace"),428,388,195);
    label(ui::tr(L"HTTPS origin"),24,439,430,TextTone::muted);label(ui::tr(L"Account label"),490,439,446,TextTone::muted);add(Origin,L"EDIT",L"",24,464,445,28,WS_BORDER|WS_TABSTOP|ES_AUTOHSCROLL);add(Label,L"EDIT",L"",490,464,446,28,WS_BORDER|WS_TABSTOP|ES_AUTOHSCROLL);
    label(ui::tr(L"Username"),24,507,445,TextTone::muted);label(ui::tr(L"Password"),490,507,446,TextTone::muted);add(Username,L"EDIT",L"",24,532,445,28,WS_BORDER|WS_TABSTOP|ES_AUTOHSCROLL);add(Password,L"EDIT",L"",490,532,446,28,WS_BORDER|WS_TABSTOP|ES_AUTOHSCROLL|ES_PASSWORD);button(Save,ui::tr(L"Save account"),24,582,165);
    add(SaveSensitive,L"BUTTON",ui::tr(L"Sensitive account (grant individually)"),205,582,400,28,BS_AUTOCHECKBOX|WS_TABSTOP);
    building_page=4;
    label(ui::tr(L"Agent commands and returned evidence"),24,116,870,TextTone::heading);
    label(ui::tr(L"Captured only while enabled. Tokens and input values are redacted. Clear or disable to erase."),24,144,912,TextTone::muted);
    button(DeveloperToggle,ui::tr(L"Enable developer mode"),24,177,230);button(DeveloperClear,ui::tr(L"Clear trace"),266,177,130);
    button(UncertainClickToggle,ui::tr(L"Collect uncertain agent clicks"),24,217,280);button(UncertainClickFolder,ui::tr(L"Open log folder"),316,217,150);button(UncertainClickClear,ui::tr(L"Clear click log"),478,217,150);
    add(UncertainClickStatus,L"STATIC",ui::tr(L"Collection off"),640,217,296,28);text_style(controls.at(UncertainClickStatus),TextTone::muted,small_font);
    add(DeveloperCommands,L"LISTBOX",L"",24,257,912,90,WS_BORDER|WS_VSCROLL|WS_HSCROLL|LBS_NOTIFY|WS_TABSTOP);
    label(ui::tr(L"Request / response / rendered observation"),24,358,490,TextTone::muted);label(ui::tr(L"Screenshot returned to the agent"),550,358,386,TextTone::muted);
    add(DeveloperDetails,L"EDIT",L"",24,385,510,225,WS_BORDER|ES_MULTILINE|ES_READONLY|ES_AUTOHSCROLL|WS_VSCROLL|WS_HSCROLL|WS_TABSTOP);
    SendMessageW(controls.at(DeveloperDetails),EM_SETLIMITTEXT,4*1024*1024,0);
    add(DeveloperImage,L"STATIC",L"",550,385,386,225,WS_BORDER|SS_OWNERDRAW);
    building_page=3;
    label(ui::tr(L"Legacy copied extensions"),24,116,870,TextTone::heading);
    text_style(add(0,L"STATIC",ui::tr(L"Extensions run in every non-private workspace. They can read and change websites, including pages agents use, and can see what you type there. Add only extensions you trust."),24,144,912,40),TextTone::muted,small_font);
    add(ExtensionList,WC_LISTVIEWW,L"",24,192,912,250,WS_BORDER|LVS_REPORT|LVS_SINGLESEL|LVS_SHOWSELALWAYS|WS_TABSTOP);{auto list=controls.at(ExtensionList);ListView_SetExtendedListViewStyle(list,LVS_EX_FULLROWSELECT|LVS_EX_DOUBLEBUFFER);int column=0;
      for(const auto& [title,width]:std::vector<std::pair<const wchar_t*,int>>{{ui::tr(L"Name"),330},{ui::tr(L"Version"),110},{ui::tr(L"Status"),240},{ui::tr(L"Extension ID"),230}}){LVCOLUMNW value{};value.mask=LVCF_TEXT|LVCF_WIDTH;value.cx=ui::dip(window,width);value.pszText=const_cast<LPWSTR>(title);ListView_InsertColumn(list,column++,&value);}}
    button(ExtensionLoad,ui::tr(L"Load unpacked…"),24,456,170,ButtonTone::primary);button(ExtensionToggle,ui::tr(L"Disable"),206,456,130);button(ExtensionRemove,ui::tr(L"Remove"),348,456,110,ButtonTone::caution);
    button(ExtensionOptions,ui::tr(L"Open options"),470,456,160);button(ExtensionPopup,ui::tr(L"Open popup page"),642,456,180);
    button(ExtensionWebStore,ui::tr(L"Install from Chrome Web Store link…"),24,504,380,ButtonTone::primary);
    text_style(add(0,L"STATIC",ui::tr(L"Manifest V3 only. Review permissions before installing. Changes apply after restart; automatic extension updates and toolbar popups are not available."),24,550,912,48),TextTone::muted,small_font);
    building_page=5;
    text_style(add(ActivitySummary,L"STATIC",L"",24,118,912,26),TextTone::heading,heading_font);
    add(ActivityTabs,L"LISTBOX",L"",24,151,912,170,WS_BORDER|WS_TABSTOP|WS_VSCROLL|LBS_NOTIFY);
    button(ActivityVisit,ui::tr(L"Go to tab"),24,333,152,ButtonTone::primary);
    button(ActivityManage,ui::tr(L"Manage workspace"),188,333,215);
    label(ui::tr(L"Recent operations"),24,385,900,TextTone::heading);
    label(ui::tr(L"Last 20 results in this session. A completed command does not confirm website success."),24,412,910,TextTone::muted);
    add(ActivityRecent,L"LISTBOX",L"",24,440,912,162,WS_BORDER|WS_TABSTOP|WS_VSCROLL);
    building_page=6;
    label(ui::tr(L"1   Choose your host settings and run the command in PowerShell"),24,118,910,TextTone::heading);
    auto formats=add(SetupFormat,L"LISTBOX",L"",24,150,270,60,WS_BORDER|WS_TABSTOP|LBS_NOTIFY);
    for(auto item:{L"JSON    (mcpServers)",L"TOML   (mcp_servers)"})SendMessageW(formats,LB_ADDSTRING,0,reinterpret_cast<LPARAM>(item));
    SendMessageW(formats,LB_SETCURSEL,0,0);
    add(SetupCommand,L"EDIT",L"",307,150,629,89,WS_BORDER|WS_TABSTOP|ES_READONLY|ES_MULTILINE|ES_AUTOVSCROLL|WS_VSCROLL);
    button(SetupCopy,ui::tr(L"Copy command"),24,216,270);
    label(ui::tr(L"2   Approve access to one new workspace"),24,266,910,TextTone::heading);
    auto presets=add(SetupAccess,L"LISTBOX",L"",24,298,912,58,WS_BORDER|WS_TABSTOP|LBS_NOTIFY);
    for(auto item:{ui::tr(L"Read only   ·   Observe pages you open"),ui::tr(L"Interact   ·   Also allow navigation, clicks and typing")})
      SendMessageW(presets,LB_ADDSTRING,0,reinterpret_cast<LPARAM>(item));
    label(ui::tr(L"Both options exclude existing workspaces, saved passwords, uploads and downloads."),24,361,910,TextTone::muted);
    text_style(add(SetupState,L"STATIC",L"",24,387,912,25,SS_NOPREFIX),TextTone::normal,font);
    button(SetupApprove,ui::tr(L"Approve pairing"),24,418,180,ButtonTone::primary);
    button(SetupDeny,ui::tr(L"Deny"),216,418,116);
    button(SetupRestart,ui::tr(L"Start over"),756,418,180);
    label(ui::tr(L"3   Add Xenon to your host and try a task"),24,469,910,TextTone::heading);
    text_style(add(0,L"STATIC",ui::tr(L"Merge the entry printed in PowerShell into your host settings and restart the host. Open a public page in the new workspace, then ask your agent to list granted workspaces and describe the heading on that tab."),24,500,905,59),TextTone::normal,font);
    button(SetupOpen,ui::tr(L"Open blank tab in new workspace"),24,568,345);
    building_page=-1;text_style(add(Status,L"STATIC",ui::tr(L"Choose a section to manage clients, workspaces or saved passwords."),24,635,912,34),TextTone::status,small_font);SetTimer(window,1,750,nullptr);WTSRegisterSessionNotification(window,NOTIFY_FOR_THIS_SESSION);refresh();apply_theme();layout_main();
  }
  static LRESULT CALLBACK proc(HWND h,UINT msg,WPARAM wp,LPARAM lp){try{return dispatch_proc(h,msg,wp,lp);}catch(...){return msg==WM_NCCREATE?FALSE:msg==WM_CREATE?-1:0;}}
  static LRESULT CALLBACK dispatch_proc(HWND h,UINT msg,WPARAM wp,LPARAM lp){
    auto self=reinterpret_cast<Impl*>(GetWindowLongPtrW(h,GWLP_USERDATA));
    if(msg==WM_NCCREATE){self=static_cast<Impl*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);self->window=h;SetWindowLongPtrW(h,GWLP_USERDATA,reinterpret_cast<LONG_PTR>(self));}
    if(!self)return DefWindowProcW(h,msg,wp,lp);
    LRESULT painted{};if(self->theme_message(h,msg,wp,lp,painted))return painted;
    switch(msg){
      case WM_CREATE:self->build();return 0;
      case WM_COMMAND:if(HIWORD(wp)==LBN_DBLCLK&&LOWORD(wp)==ActivityTabs)self->command(ActivityVisit);
        else if(HIWORD(wp)==LBN_SELCHANGE&&LOWORD(wp)==SetupFormat){self->update_setup_command();self->refresh();}
        else if(HIWORD(wp)==LBN_DBLCLK&&LOWORD(wp)==Workspaces)self->show_configuration(true);else if(HIWORD(wp)==LBN_SELCHANGE)self->refresh();else if(HIWORD(wp)==BN_CLICKED)self->command(LOWORD(wp));return 0;
      case WM_SIZE:self->layout_main();return 0;
      case WM_DRAWITEM:{auto item=reinterpret_cast<DRAWITEMSTRUCT*>(lp);if(item&&item->CtlID==DeveloperImage){self->draw_developer_image(*item);return TRUE;}return DefWindowProcW(h,msg,wp,lp);}
      case WM_SETTINGCHANGE:case WM_THEMECHANGED:self->apply_theme();return 0;
      case WM_DPICHANGED:{auto rect=reinterpret_cast<RECT*>(lp);const HFONT previous[]{self->font,self->heading_font,self->brand_font,self->small_font};
        self->font=ui::font(h);self->heading_font=ui::font(h,16,FW_SEMIBOLD);self->brand_font=ui::font(h,24,FW_SEMIBOLD);self->small_font=ui::font(h,13);
        const HFONT current[]{self->font,self->heading_font,self->brand_font,self->small_font};
        for(const auto& placement:self->placements){const auto face=reinterpret_cast<HFONT>(SendMessageW(placement.control,WM_GETFONT,0,0));for(int n=0;n<4;++n)if(face==previous[n]){SendMessageW(placement.control,WM_SETFONT,reinterpret_cast<WPARAM>(current[n]),TRUE);break;}}
        for(auto face:previous)DeleteObject(face);for(const auto& placement:self->placements)ui::control_theme(placement.control);SetWindowPos(h,nullptr,rect->left,rect->top,rect->right-rect->left,rect->bottom-rect->top,SWP_NOACTIVATE|SWP_NOZORDER);self->layout_main();return 0;}
      case WM_GETMINMAXINFO:{auto value=reinterpret_cast<MINMAXINFO*>(lp);value->ptMinTrackSize={ui::dip(h,1160),ui::dip(h,750)};return 0;}
      case WM_TIMER:if(!self->applied_palette||*self->applied_palette!=ui::palette())self->apply_theme();self->poll_extension_install();self->poll_login_prompts();self->poll_autofill();self->poll_dialog_notices();self->poll_removal_results();self->poll_updates();self->automatic_update_check();self->sync_update_button();self->refresh();return 0;
      case LoginNotice:self->poll_login_prompts();return 0;
      case DialogNotice:self->poll_dialog_notices();return 0;
      case RemovalNotice:self->poll_removal_results();return 0;
      case AutofillNotice:self->poll_autofill();return 0;
      case StatusNotice:self->poll_status();return 0;
      case WM_NOTIFY:{const auto notice=reinterpret_cast<NMHDR*>(lp);const auto list=self->controls.find(ExtensionList);if(notice&&notice->code==LVN_ITEMCHANGED&&list!=self->controls.end()&&notice->hwndFrom==list->second)self->extension_buttons();return 0;}
      case WM_CLOSE:self->close_extension_install();ShowWindow(h,SW_HIDE);return 0;
      case WM_WTSSESSION_CHANGE:if(wp==WTS_SESSION_LOCK){self->close_extension_install();self->clear_login_prompts();self->clear_autofill();self->vault.set_locked(true);self->engine.cancel_login_prompts();self->broker.stop_all();self->status(ui::tr(L"Windows session locked. Agent control stopped."));}else if(wp==WTS_SESSION_UNLOCK)self->vault.set_locked(false);return 0;
      case WM_DESTROY:KillTimer(h,1);WTSUnRegisterSessionNotification(h);return 0;
      default:return DefWindowProcW(h,msg,wp,lp);
    }
  }
};
NativeUi::NativeUi(Broker& b,CefEngine& e,Vault& v,FilePolicy& f,ExtensionStore& x,const std::wstring& pipe):impl_(std::make_unique<Impl>(b,e,v,f,x)){
  impl_->pipe_name=pipe;
  INITCOMMONCONTROLSEX common{sizeof(common),ICC_LISTVIEW_CLASSES};InitCommonControlsEx(&common);
  WNDCLASSW wc{};wc.lpfnWndProc=Impl::proc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"XenonControlCenter";wc.hCursor=LoadCursorW(nullptr,IDC_ARROW);RegisterClassW(&wc);
  CreateWindowExW(WS_EX_CONTROLPARENT,wc.lpszClassName,ui::tr(L"Xenon Controls"),WS_OVERLAPPEDWINDOW|WS_CLIPCHILDREN,CW_USEDEFAULT,CW_USEDEFAULT,ui::dip(GetDesktopWindow(),1220),ui::dip(GetDesktopWindow(),810),nullptr,nullptr,wc.hInstance,impl_.get());
  e.set_save_prompt_callback([self=impl_.get()](const std::string& candidate,CefWindowHandle source){self->notify_login(candidate,source);});
  e.set_autofill_prompt_callback([self=impl_.get()](const Json& offer,CefWindowHandle source){self->notify_autofill(offer,source);});
  e.set_dialog_callback([self=impl_.get()](const std::string& tab_id){self->notify_dialog(tab_id);});
}
NativeUi::~NativeUi(){
  impl_->close_extension_install();if(impl_->extension_worker.joinable())impl_->extension_worker.join();
  impl_->broker.set_developer_mode(false);impl_->clear_developer_image();
  impl_->engine.set_save_prompt_callback({});impl_->engine.set_autofill_prompt_callback({});impl_->engine.set_dialog_callback({});
  {std::lock_guard lock(impl_->autofill_results->mutex);impl_->autofill_results->alive=false;impl_->autofill_results->values.clear();}
  {std::lock_guard lock(impl_->update_state->mutex);impl_->update_state->alive=false;impl_->update_state->cancel=true;}
  for(auto& config:impl_->configurations){if(config->window)DestroyWindow(config->window);if(config->face)DeleteObject(config->face);}
  impl_->close_updates();
  impl_->clear_login_prompts();impl_->clear_autofill();if(impl_->file_window)DestroyWindow(impl_->file_window);if(impl_->window)DestroyWindow(impl_->window);
  for(auto face:{impl_->font,impl_->heading_font,impl_->brand_font,impl_->small_font})if(face)DeleteObject(face);
  for(auto brush:{impl_->canvas_brush,impl_->surface_brush,impl_->navy_brush})if(brush)DeleteObject(brush);
}
void NativeUi::show(){impl_->apply_theme();impl_->refresh();ShowWindow(impl_->window,SW_SHOWNORMAL);SetForegroundWindow(impl_->window);}
void NativeUi::set_tab_callback(std::function<void(const std::string&)> callback){impl_->open_agent_tab=std::move(callback);}
void NativeUi::show_updates(){impl_->show_updates();}
std::string NativeUi::available_update() const {return impl_->available_update();}
void NativeUi::show_section(Section section,const std::string& select){impl_->show_section(static_cast<int>(section),select);}
void NativeUi::request_autofill(const std::string& tab){impl_->toolbar_autofill_tabs.insert(tab);impl_->request_autofill(tab);}
void NativeUi::set_update_install_callback(std::function<void(std::shared_ptr<updates::InstallerLaunch>)> callback){impl_->update_install_callback=std::move(callback);}
bool NativeUi::pretranslate(MSG& message){
  // A click outside the account list closes it, as in Chromium.
  if(impl_->autofill_window&&!impl_->autofill_pending&&(message.message==WM_LBUTTONDOWN||message.message==WM_RBUTTONDOWN||message.message==WM_MBUTTONDOWN||message.message==WM_NCLBUTTONDOWN)&&message.hwnd!=impl_->autofill_window)
    impl_->close_autofill(true);
  if(message.message<WM_KEYFIRST||message.message>WM_KEYLAST)return false;
  if(impl_->autofill_key(message))return true;
  const auto root=GetAncestor(message.hwnd,GA_ROOT);
  bool belongs=root==impl_->window||root==impl_->file_window||root==impl_->login_window||root==impl_->autofill_window||root==impl_->update_window||root==impl_->extension_window;
  for(const auto& config:impl_->configurations)belongs=belongs||root==config->window;
  return belongs&&IsDialogMessageW(root,&message)!=FALSE;
}
}
