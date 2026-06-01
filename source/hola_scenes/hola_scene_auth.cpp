#include "hola_scene_auth.hpp"
#include "../hola/hola_util.hpp"
#include "hola_scene_demo.hpp"
extern "C"
{
    #include "../spotifymgr.h"
    #include "log.h"
}

int HolaSceneAuth::onInteract(HolaInteraction e)
{
    HOLA_INTERACT_PT(this->title);
    HOLA_INTERACT_PT(this->username);
    HOLA_INTERACT_PT(this->password);
    HOLA_INTERACT_PT(this->button);

    return 0;
}

int HolaSceneAuth::onAuthenticated()
{
    log_info("onAuthenticated\n");
    hola_set_scene(new HolaSceneDemo(this->getFootprint()));
    return 0;
}

int HolaSceneAuth::onButtonPressed()
{
    log_info("Button was pressed!\n");
    this->button.setRealContent((char*)"..."); //logging button press and setting "..." to indicate we're working on authenticating. the real content will be set in onAuthenticated when we know whether authentication succeeded or failed.

    if (spotifymgr_has_stored_credentials()) //if we have stored credentials, use those instead of the ones in the input fields. this allows us to skip the login screen on subsequent runs after the first successful login, while still allowing the user to log out by deleting the stored credentials file.
    {
        log_info("[AUTH UI] Found /90spot_credentials.json. Using stored credentials.\n");

        if (spotifymgr_authenticate_stored(onAuthenticated_forwarder, this) < 0)
        {
            log_error("[AUTH UI] Failed to start stored-credential authentication.\n");
            return -1;
        }

        return 0;
    }

    if (this->username.getContent() == NULL || this->password.getContent() == NULL){ //if we don't have stored credentials, but the username/password fields are incomplete, log a warning and don't attempt to authenticate. this prevents us from trying to authenticate with empty credentials, which would fail and also cause us to lose the contents of the username/password fields (since we set the button content to "..." to indicate we're working on authenticating, and we don't want to overwrite the username/password fields with "..." if we're not actually trying to authenticate).
        log_warn("[AUTH UI] No stored credentials file found, and username/password fields are incomplete.\n");
        this->button.clearRealContent();
        return 0;
    }

    if (spotifymgr_authenticate(this->username.getContent(), this->password.getContent(), onAuthenticated_forwarder, this) < 0) //attempt to authenticate with the provided username/password. if this fails, log an error and return, but don't change the button content (since we're not sure if the failure was due to bad credentials or some other issue, and we don't want to overwrite the username/password fields with "..." if we're not actually trying to authenticate).
    {
        log_error("[AUTH UI] Failed to start username/password authentication.\n");
        return -1;
    }
    return 0;
}

int HolaSceneAuth::render(SDL_Renderer* renderer)
{
    HOLA_RENDER_CLEAR(14, 14, 14);
    
    HOLA_RENDER_PT(this->title);
    HOLA_RENDER_PT(this->username);
    HOLA_RENDER_PT(this->password);
    HOLA_RENDER_PT(this->button);
    
    return 0;
}