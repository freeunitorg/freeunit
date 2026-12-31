
import java.io.IOException;

import javax.servlet.ServletException;
import javax.servlet.annotation.WebServlet;
import javax.servlet.http.HttpServlet;
import javax.servlet.http.HttpServletRequest;
import javax.servlet.http.HttpServletResponse;

@WebServlet("/")
public class app extends HttpServlet
{
    @Override
    public void doGet(HttpServletRequest request, HttpServletResponse response)
        throws IOException, ServletException
    {
        response.addHeader("X-Local-Addr", request.getLocalAddr());
        response.addHeader("X-Local-Name", request.getLocalName());
        response.addIntHeader("X-Local-Port", request.getLocalPort());
        response.addIntHeader("X-Server-Port", request.getServerPort());
        response.addHeader("X-Remote-Addr", request.getRemoteAddr());
        response.addHeader("X-Remote-Host", request.getRemoteHost());
        response.addIntHeader("X-Remote-Port", request.getRemotePort());
    }
}
